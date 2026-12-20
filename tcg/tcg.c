/*
 * Tiny Code Generator for QEMU
 *
 * Copyright (c) 2008 Fabrice Bellard
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */

#include "qemu/osdep.h"

/* Define to jump the ELF file used to communicate with GDB.  */
#undef DEBUG_JIT

#include "qemu/error-report.h"
#include "qemu/cutils.h"
#include "qemu/host-utils.h"
#include "qemu/qemu-print.h"
#include "qemu/cacheflush.h"
#include "qemu/cacheinfo.h"
#include "qemu/timer.h"
#include "exec/target_page.h"
#include "exec/translation-block.h"
#include "exec/tlb-common.h"
#include "tcg/startup.h"
#include "tcg/tcg-op-common.h"

#if UINTPTR_MAX == UINT32_MAX
# define ELF_CLASS  ELFCLASS32
#else
# define ELF_CLASS  ELFCLASS64
#endif
#if HOST_BIG_ENDIAN
# define ELF_DATA   ELFDATA2MSB
#else
# define ELF_DATA   ELFDATA2LSB
#endif

#include "elf.h"
#include "exec/log.h"
#include "tcg/tcg-ldst.h"
#include "tcg/tcg-temp-internal.h"
#include "tcg-internal.h"
#include "tcg/perf.h"
#include "tcg-has.h"
#ifdef CONFIG_USER_ONLY
#include "user/guest-base.h"
#endif

/* Forward declarations for functions declared in tcg-target.c.inc and
   used here. */
static void tcg_target_init(TCGContext *s);
static void tcg_target_qemu_prologue(TCGContext *s);
static bool patch_reloc(tcg_insn_unit *code_ptr, int type,
                        intptr_t value, intptr_t addend);
static void tcg_out_nop_fill(tcg_insn_unit *p, int count);

typedef struct TCGLabelQemuLdst TCGLabelQemuLdst;
static bool tcg_out_qemu_ld_slow_path(TCGContext *s, TCGLabelQemuLdst *l);
static bool tcg_out_qemu_st_slow_path(TCGContext *s, TCGLabelQemuLdst *l);

/* The CIE and FDE header definitions will be common to all hosts.  */
typedef struct {
    uint32_t len __attribute__((aligned((sizeof(void *)))));
    uint32_t id;
    uint8_t version;
    char augmentation[1];
    uint8_t code_align;
    uint8_t data_align;
    uint8_t return_column;
} DebugFrameCIE;

typedef struct QEMU_PACKED {
    uint32_t len __attribute__((aligned((sizeof(void *)))));
    uint32_t cie_offset;
    uintptr_t func_start;
    uintptr_t func_len;
} DebugFrameFDEHeader;

typedef struct QEMU_PACKED {
    DebugFrameCIE cie;
    DebugFrameFDEHeader fde;
} DebugFrameHeader;

struct TCGLabelQemuLdst {
    bool is_ld;             /* qemu_ld: true, qemu_st: false */
    MemOpIdx oi;
    TCGType type;           /* result type of a load */
    TCGReg addr_reg;        /* reg index for guest virtual addr */
    int32_t addr_ofs;       /* constant to add to it, see qemu_ldst_ofs */
    TCGReg datalo_reg;      /* reg index for low word to be loaded or stored */
    TCGReg datahi_reg;      /* reg index for high word to be loaded or stored */
    const tcg_insn_unit *raddr;   /* addr of the next IR of qemu_ld/st IR */
    tcg_insn_unit *label_ptr[2]; /* label pointers to be updated */
    QSIMPLEQ_ENTRY(TCGLabelQemuLdst) next;
};

static void tcg_register_jit_int(const void *buf, size_t size,
                                 const void *debug_frame,
                                 size_t debug_frame_size)
    __attribute__((unused));

/* Forward declarations for functions declared and used in tcg-target.c.inc. */
static void tcg_out_tb_start(TCGContext *s);
static void tcg_out_ld(TCGContext *s, TCGType type, TCGReg ret, TCGReg arg1,
                       intptr_t arg2);
static bool tcg_out_mov(TCGContext *s, TCGType type, TCGReg ret, TCGReg arg);
static void tcg_out_movi(TCGContext *s, TCGType type,
                         TCGReg ret, tcg_target_long arg);
static void tcg_out_ext8s(TCGContext *s, TCGType type, TCGReg ret, TCGReg arg);
static void tcg_out_ext16s(TCGContext *s, TCGType type, TCGReg ret, TCGReg arg);
static void tcg_out_ext8u(TCGContext *s, TCGReg ret, TCGReg arg);
static void tcg_out_ext16u(TCGContext *s, TCGReg ret, TCGReg arg);
static void tcg_out_ext32s(TCGContext *s, TCGReg ret, TCGReg arg);
static void tcg_out_ext32u(TCGContext *s, TCGReg ret, TCGReg arg);
static void tcg_out_exts_i32_i64(TCGContext *s, TCGReg ret, TCGReg arg);
static void tcg_out_extu_i32_i64(TCGContext *s, TCGReg ret, TCGReg arg);
static void tcg_out_extrl_i64_i32(TCGContext *s, TCGReg ret, TCGReg arg);
static void tcg_out_addi_ptr(TCGContext *s, TCGReg, TCGReg, tcg_target_long);
static bool tcg_out_xchg(TCGContext *s, TCGType type, TCGReg r1, TCGReg r2);
static void tcg_out_exit_tb(TCGContext *s, uintptr_t arg);
static void tcg_out_goto_tb(TCGContext *s, int which);
static void tcg_out_goto_ptr(TCGContext *s, TCGReg dest);
static void tcg_out_mb(TCGContext *s, unsigned bar);
static void tcg_out_br(TCGContext *s, TCGLabel *l);
static void tcg_out_set_carry(TCGContext *s);
static void tcg_out_set_borrow(TCGContext *s);
#if TCG_TARGET_MAYBE_vec
static bool tcg_out_dup_vec(TCGContext *s, TCGType type, unsigned vece,
                            TCGReg dst, TCGReg src);
static bool tcg_out_dupm_vec(TCGContext *s, TCGType type, unsigned vece,
                             TCGReg dst, TCGReg base, intptr_t offset);
static void tcg_out_dupi_vec(TCGContext *s, TCGType type, unsigned vece,
                             TCGReg dst, int64_t arg);
static void tcg_out_vec_op(TCGContext *s, TCGOpcode opc,
                           unsigned vecl, unsigned vece,
                           const TCGArg args[TCG_MAX_OP_ARGS],
                           const int const_args[TCG_MAX_OP_ARGS]);
#else
static inline bool tcg_out_dup_vec(TCGContext *s, TCGType type, unsigned vece,
                                   TCGReg dst, TCGReg src)
{
    g_assert_not_reached();
}
static inline bool tcg_out_dupm_vec(TCGContext *s, TCGType type, unsigned vece,
                                    TCGReg dst, TCGReg base, intptr_t offset)
{
    g_assert_not_reached();
}
static inline void tcg_out_dupi_vec(TCGContext *s, TCGType type, unsigned vece,
                                    TCGReg dst, int64_t arg)
{
    g_assert_not_reached();
}
static inline void tcg_out_vec_op(TCGContext *s, TCGOpcode opc,
                                  unsigned vecl, unsigned vece,
                                  const TCGArg args[TCG_MAX_OP_ARGS],
                                  const int const_args[TCG_MAX_OP_ARGS])
{
    g_assert_not_reached();
}
int tcg_can_emit_vec_op(TCGOpcode o, TCGType t, unsigned ve)
{
    return 0;
}
#endif
static void tcg_out_st(TCGContext *s, TCGType type, TCGReg arg, TCGReg arg1,
                       intptr_t arg2);
static bool tcg_out_sti(TCGContext *s, TCGType type, TCGArg val,
                        TCGReg base, intptr_t ofs);
static void tcg_out_call(TCGContext *s, const tcg_insn_unit *target,
                         const TCGHelperInfo *info);
static TCGReg tcg_target_call_oarg_reg(TCGCallReturnKind kind, int slot);
static bool tcg_target_const_match(int64_t val, int ct,
                                   TCGType type, TCGCond cond, int vece);

#ifndef CONFIG_USER_ONLY
#define guest_base  ({ qemu_build_not_reached(); (uintptr_t)0; })
#endif

typedef struct TCGLdstHelperParam {
    TCGReg (*ra_gen)(TCGContext *s, const TCGLabelQemuLdst *l, int arg_reg);
    unsigned ntmp;
    int tmp[3];
} TCGLdstHelperParam;

static void tcg_out_ld_helper_args(TCGContext *s, const TCGLabelQemuLdst *l,
                                   const TCGLdstHelperParam *p)
    __attribute__((unused));
static void tcg_out_ld_helper_ret(TCGContext *s, const TCGLabelQemuLdst *l,
                                  bool load_sign, const TCGLdstHelperParam *p)
    __attribute__((unused));
static void tcg_out_st_helper_args(TCGContext *s, const TCGLabelQemuLdst *l,
                                   const TCGLdstHelperParam *p)
    __attribute__((unused));

static void * const qemu_ld_helpers[MO_SSIZE + 1] __attribute__((unused)) = {
    [MO_UB] = helper_ldub_mmu,
    [MO_SB] = helper_ldsb_mmu,
    [MO_UW] = helper_lduw_mmu,
    [MO_SW] = helper_ldsw_mmu,
    [MO_UL] = helper_ldul_mmu,
    [MO_UQ] = helper_ldq_mmu,
    [MO_SL] = helper_ldsl_mmu,
    [MO_128] = helper_ld16_mmu,
};

static void * const qemu_st_helpers[MO_SIZE + 1] __attribute__((unused)) = {
    [MO_8]  = helper_stb_mmu,
    [MO_16] = helper_stw_mmu,
    [MO_32] = helper_stl_mmu,
    [MO_64] = helper_stq_mmu,
    [MO_128] = helper_st16_mmu,
};

typedef struct {
    MemOp atom;   /* lg2 bits of atomicity required */
    MemOp align;  /* lg2 bits of alignment to use */
} TCGAtomAlign;

static TCGAtomAlign atom_and_align_for_opc(TCGContext *s, MemOp opc,
                                           MemOp host_atom, bool allow_two_ops)
    __attribute__((unused));

TCGContext tcg_init_ctx;
__thread TCGContext *tcg_ctx;

TCGContext **tcg_ctxs;
unsigned int tcg_cur_ctxs;
unsigned int tcg_max_ctxs;
TCGv_env tcg_env;
const void *tcg_code_gen_epilogue;
ptrdiff_t tcg_splitwx_diff;

#ifndef CONFIG_TCG_INTERPRETER
tcg_prologue_fn *tcg_qemu_tb_exec;
#endif

static TCGRegSet tcg_target_available_regs[TCG_TYPE_COUNT];
static TCGRegSet tcg_target_call_clobber_regs;

#if TCG_TARGET_INSN_UNIT_SIZE == 1
static __attribute__((unused)) inline void tcg_out8(TCGContext *s, uint8_t v)
{
    *s->code_ptr++ = v;
}

static __attribute__((unused)) inline void tcg_patch8(tcg_insn_unit *p,
                                                      uint8_t v)
{
    *p = v;
}
#endif

#if TCG_TARGET_INSN_UNIT_SIZE <= 2
static __attribute__((unused)) inline void tcg_out16(TCGContext *s, uint16_t v)
{
    if (TCG_TARGET_INSN_UNIT_SIZE == 2) {
        *s->code_ptr++ = v;
    } else {
        tcg_insn_unit *p = s->code_ptr;
        memcpy(p, &v, sizeof(v));
        s->code_ptr = p + (2 / TCG_TARGET_INSN_UNIT_SIZE);
    }
}

static __attribute__((unused)) inline void tcg_patch16(tcg_insn_unit *p,
                                                       uint16_t v)
{
    if (TCG_TARGET_INSN_UNIT_SIZE == 2) {
        *p = v;
    } else {
        memcpy(p, &v, sizeof(v));
    }
}
#endif

#if TCG_TARGET_INSN_UNIT_SIZE <= 4
static __attribute__((unused)) inline void tcg_out32(TCGContext *s, uint32_t v)
{
    if (TCG_TARGET_INSN_UNIT_SIZE == 4) {
        *s->code_ptr++ = v;
    } else {
        tcg_insn_unit *p = s->code_ptr;
        memcpy(p, &v, sizeof(v));
        s->code_ptr = p + (4 / TCG_TARGET_INSN_UNIT_SIZE);
    }
}

static __attribute__((unused)) inline void tcg_patch32(tcg_insn_unit *p,
                                                       uint32_t v)
{
    if (TCG_TARGET_INSN_UNIT_SIZE == 4) {
        *p = v;
    } else {
        memcpy(p, &v, sizeof(v));
    }
}
#endif

#if TCG_TARGET_INSN_UNIT_SIZE <= 8
static __attribute__((unused)) inline void tcg_out64(TCGContext *s, uint64_t v)
{
    if (TCG_TARGET_INSN_UNIT_SIZE == 8) {
        *s->code_ptr++ = v;
    } else {
        tcg_insn_unit *p = s->code_ptr;
        memcpy(p, &v, sizeof(v));
        s->code_ptr = p + (8 / TCG_TARGET_INSN_UNIT_SIZE);
    }
}

static __attribute__((unused)) inline void tcg_patch64(tcg_insn_unit *p,
                                                       uint64_t v)
{
    if (TCG_TARGET_INSN_UNIT_SIZE == 8) {
        *p = v;
    } else {
        memcpy(p, &v, sizeof(v));
    }
}
#endif

/* label relocation processing */

static void tcg_out_reloc(TCGContext *s, tcg_insn_unit *code_ptr, int type,
                          TCGLabel *l, intptr_t addend)
{
    TCGRelocation *r = tcg_malloc(sizeof(TCGRelocation));

    r->type = type;
    r->ptr = code_ptr;
    r->addend = addend;
    QSIMPLEQ_INSERT_TAIL(&l->relocs, r, next);
}

static void tcg_out_label(TCGContext *s, TCGLabel *l)
{
    tcg_debug_assert(!l->has_value);
    l->has_value = 1;
    l->u.value_ptr = tcg_splitwx_to_rx(s->code_ptr);
    /* Other paths arrive here with other flags. */
    s->setcond_cf_ptr = NULL;
}

TCGLabel *gen_new_label(void)
{
    TCGContext *s = tcg_ctx;
    TCGLabel *l = tcg_malloc(sizeof(TCGLabel));

    memset(l, 0, sizeof(TCGLabel));
    l->id = s->nb_labels++;
    QSIMPLEQ_INIT(&l->branches);
    QSIMPLEQ_INIT(&l->relocs);

    QSIMPLEQ_INSERT_TAIL(&s->labels, l, next);

    return l;
}

static bool tcg_resolve_relocs(TCGContext *s)
{
    TCGLabel *l;

    QSIMPLEQ_FOREACH(l, &s->labels, next) {
        TCGRelocation *r;
        uintptr_t value = l->u.value;

        QSIMPLEQ_FOREACH(r, &l->relocs, next) {
            if (!patch_reloc(r->ptr, r->type, value, r->addend)) {
                return false;
            }
        }
    }
    return true;
}

static void set_jmp_reset_offset(TCGContext *s, int which)
{
    /*
     * We will check for overflow at the end of the opcode loop in
     * tcg_gen_code, where we bound tcg_current_code_size to UINT16_MAX.
     */
    s->gen_tb->jmp_reset_offset[which] = tcg_current_code_size(s);
}

static void G_GNUC_UNUSED set_jmp_insn_offset(TCGContext *s, int which)
{
    /*
     * We will check for overflow at the end of the opcode loop in
     * tcg_gen_code, where we bound tcg_current_code_size to UINT16_MAX.
     */
    s->gen_tb->jmp_insn_offset[which] = tcg_current_code_size(s);
}

static uintptr_t G_GNUC_UNUSED get_jmp_target_addr(TCGContext *s, int which)
{
    /*
     * Return the read-execute version of the pointer, for the benefit
     * of any pc-relative addressing mode.
     */
    return (uintptr_t)tcg_splitwx_to_rx(&s->gen_tb->jmp_target_addr[which]);
}

static int __attribute__((unused))
tlb_mask_table_ofs(TCGContext *s, int which)
{
    int fi = mmuidx_to_fast_index(which);
    return (offsetof(CPUNegativeOffsetState, tlb.f[fi]) -
            sizeof(CPUNegativeOffsetState));
}

/* Signal overflow, starting over with fewer guest insns. */
static G_NORETURN
void tcg_raise_tb_overflow(TCGContext *s)
{
    siglongjmp(s->jmp_trans, -2);
}

/*
 * Used by tcg_out_movext{1,2} to hold the arguments for tcg_out_movext.
 * By the time we arrive at tcg_out_movext1, @dst is always a TCGReg.
 *
 * However, tcg_out_helper_load_slots reuses this field to hold an
 * argument slot number (which may designate a argument register or an
 * argument stack slot), converting to TCGReg once all arguments that
 * are destined for the stack are processed.
 */
typedef struct TCGMovExtend {
    unsigned dst;
    TCGReg src;
    TCGType dst_type;
    TCGType src_type;
    MemOp src_ext;
} TCGMovExtend;

/**
 * tcg_out_movext -- move and extend
 * @s: tcg context
 * @dst_type: integral type for destination
 * @dst: destination register
 * @src_type: integral type for source
 * @src_ext: extension to apply to source
 * @src: source register
 *
 * Move or extend @src into @dst, depending on @src_ext and the types.
 */
static void tcg_out_movext(TCGContext *s, TCGType dst_type, TCGReg dst,
                           TCGType src_type, MemOp src_ext, TCGReg src)
{
    switch (src_ext) {
    case MO_UB:
        tcg_out_ext8u(s, dst, src);
        break;
    case MO_SB:
        tcg_out_ext8s(s, dst_type, dst, src);
        break;
    case MO_UW:
        tcg_out_ext16u(s, dst, src);
        break;
    case MO_SW:
        tcg_out_ext16s(s, dst_type, dst, src);
        break;
    case MO_UL:
    case MO_SL:
        if (dst_type == TCG_TYPE_I32) {
            if (src_type == TCG_TYPE_I32) {
                tcg_out_mov(s, TCG_TYPE_I32, dst, src);
            } else {
                tcg_out_extrl_i64_i32(s, dst, src);
            }
        } else if (src_type == TCG_TYPE_I32) {
            if (src_ext & MO_SIGN) {
                tcg_out_exts_i32_i64(s, dst, src);
            } else {
                tcg_out_extu_i32_i64(s, dst, src);
            }
        } else {
            if (src_ext & MO_SIGN) {
                tcg_out_ext32s(s, dst, src);
            } else {
                tcg_out_ext32u(s, dst, src);
            }
        }
        break;
    case MO_UQ:
        if (dst_type == TCG_TYPE_I32) {
            tcg_out_extrl_i64_i32(s, dst, src);
        } else {
            tcg_out_mov(s, TCG_TYPE_I64, dst, src);
        }
        break;
    default:
        g_assert_not_reached();
    }
}

/* Minor variations on a theme, using a structure. */
static void tcg_out_movext1_new_src(TCGContext *s, const TCGMovExtend *i,
                                    TCGReg src)
{
    tcg_out_movext(s, i->dst_type, i->dst, i->src_type, i->src_ext, src);
}

static void tcg_out_movext1(TCGContext *s, const TCGMovExtend *i)
{
    tcg_out_movext1_new_src(s, i, i->src);
}

/**
 * tcg_out_movext2 -- move and extend two pair
 * @s: tcg context
 * @i1: first move description
 * @i2: second move description
 * @scratch: temporary register, or -1 for none
 *
 * As tcg_out_movext, for both @i1 and @i2, caring for overlap
 * between the sources and destinations.
 */

static void tcg_out_movext2(TCGContext *s, const TCGMovExtend *i1,
                            const TCGMovExtend *i2, int scratch)
{
    TCGReg src1 = i1->src;
    TCGReg src2 = i2->src;

    if (i1->dst != src2) {
        tcg_out_movext1(s, i1);
        tcg_out_movext1(s, i2);
        return;
    }
    if (i2->dst == src1) {
        TCGType src1_type = i1->src_type;
        TCGType src2_type = i2->src_type;

        if (tcg_out_xchg(s, MAX(src1_type, src2_type), src1, src2)) {
            /* The data is now in the correct registers, now extend. */
            src1 = i2->src;
            src2 = i1->src;
        } else {
            tcg_debug_assert(scratch >= 0);
            tcg_out_mov(s, src1_type, scratch, src1);
            src1 = scratch;
        }
    }
    tcg_out_movext1_new_src(s, i2, src2);
    tcg_out_movext1_new_src(s, i1, src1);
}

/**
 * tcg_out_movext3 -- move and extend three pair
 * @s: tcg context
 * @i1: first move description
 * @i2: second move description
 * @i3: third move description
 * @scratch: temporary register, or -1 for none
 *
 * As tcg_out_movext, for all of @i1, @i2 and @i3, caring for overlap
 * between the sources and destinations.
 */

static void tcg_out_movext3(TCGContext *s, const TCGMovExtend *i1,
                            const TCGMovExtend *i2, const TCGMovExtend *i3,
                            int scratch)
{
    TCGReg src1 = i1->src;
    TCGReg src2 = i2->src;
    TCGReg src3 = i3->src;

    if (i1->dst != src2 && i1->dst != src3) {
        tcg_out_movext1(s, i1);
        tcg_out_movext2(s, i2, i3, scratch);
        return;
    }
    if (i2->dst != src1 && i2->dst != src3) {
        tcg_out_movext1(s, i2);
        tcg_out_movext2(s, i1, i3, scratch);
        return;
    }
    if (i3->dst != src1 && i3->dst != src2) {
        tcg_out_movext1(s, i3);
        tcg_out_movext2(s, i1, i2, scratch);
        return;
    }

    /*
     * There is a cycle.  Since there are only 3 nodes, the cycle is
     * either "clockwise" or "anti-clockwise", and can be solved with
     * a single scratch or two xchg.
     */
    if (i1->dst == src2 && i2->dst == src3 && i3->dst == src1) {
        /* "Clockwise" */
        if (tcg_out_xchg(s, MAX(i1->src_type, i2->src_type), src1, src2)) {
            tcg_out_xchg(s, MAX(i2->src_type, i3->src_type), src2, src3);
            /* The data is now in the correct registers, now extend. */
            tcg_out_movext1_new_src(s, i1, i1->dst);
            tcg_out_movext1_new_src(s, i2, i2->dst);
            tcg_out_movext1_new_src(s, i3, i3->dst);
        } else {
            tcg_debug_assert(scratch >= 0);
            tcg_out_mov(s, i1->src_type, scratch, src1);
            tcg_out_movext1(s, i3);
            tcg_out_movext1(s, i2);
            tcg_out_movext1_new_src(s, i1, scratch);
        }
    } else if (i1->dst == src3 && i2->dst == src1 && i3->dst == src2) {
        /* "Anti-clockwise" */
        if (tcg_out_xchg(s, MAX(i2->src_type, i3->src_type), src2, src3)) {
            tcg_out_xchg(s, MAX(i1->src_type, i2->src_type), src1, src2);
            /* The data is now in the correct registers, now extend. */
            tcg_out_movext1_new_src(s, i1, i1->dst);
            tcg_out_movext1_new_src(s, i2, i2->dst);
            tcg_out_movext1_new_src(s, i3, i3->dst);
        } else {
            tcg_debug_assert(scratch >= 0);
            tcg_out_mov(s, i1->src_type, scratch, src1);
            tcg_out_movext1(s, i2);
            tcg_out_movext1(s, i3);
            tcg_out_movext1_new_src(s, i1, scratch);
        }
    } else {
        g_assert_not_reached();
    }
}

/*
 * Allocate a new TCGLabelQemuLdst entry.
 */

__attribute__((unused))
static TCGLabelQemuLdst *new_ldst_label(TCGContext *s)
{
    TCGLabelQemuLdst *l = tcg_malloc(sizeof(*l));

    memset(l, 0, sizeof(*l));
    QSIMPLEQ_INSERT_TAIL(&s->ldst_labels, l, next);

    return l;
}

/*
 * Allocate new constant pool entries.
 */

typedef struct TCGLabelPoolData {
    struct TCGLabelPoolData *next;
    tcg_insn_unit *label;
    intptr_t addend;
    int rtype;
    unsigned nlong;
    tcg_target_ulong data[];
} TCGLabelPoolData;

static TCGLabelPoolData *new_pool_alloc(TCGContext *s, int nlong, int rtype,
                                        tcg_insn_unit *label, intptr_t addend)
{
    TCGLabelPoolData *n = tcg_malloc(sizeof(TCGLabelPoolData)
                                     + sizeof(tcg_target_ulong) * nlong);

    n->label = label;
    n->addend = addend;
    n->rtype = rtype;
    n->nlong = nlong;
    return n;
}

static void new_pool_insert(TCGContext *s, TCGLabelPoolData *n)
{
    TCGLabelPoolData *i, **pp;
    int nlong = n->nlong;

    /* Insertion sort on the pool.  */
    for (pp = &s->pool_labels; (i = *pp) != NULL; pp = &i->next) {
        if (nlong > i->nlong) {
            break;
        }
        if (nlong < i->nlong) {
            continue;
        }
        if (memcmp(n->data, i->data, sizeof(tcg_target_ulong) * nlong) >= 0) {
            break;
        }
    }
    n->next = *pp;
    *pp = n;
}

/* The "usual" for generic integer code.  */
__attribute__((unused))
static void new_pool_label(TCGContext *s, tcg_target_ulong d, int rtype,
                           tcg_insn_unit *label, intptr_t addend)
{
    TCGLabelPoolData *n = new_pool_alloc(s, 1, rtype, label, addend);
    n->data[0] = d;
    new_pool_insert(s, n);
}

/* For v64 or v128, depending on the host.  */
__attribute__((unused))
static void new_pool_l2(TCGContext *s, int rtype, tcg_insn_unit *label,
                        intptr_t addend, tcg_target_ulong d0,
                        tcg_target_ulong d1)
{
    TCGLabelPoolData *n = new_pool_alloc(s, 2, rtype, label, addend);
    n->data[0] = d0;
    n->data[1] = d1;
    new_pool_insert(s, n);
}

/* For v128 or v256, depending on the host.  */
__attribute__((unused))
static void new_pool_l4(TCGContext *s, int rtype, tcg_insn_unit *label,
                        intptr_t addend, tcg_target_ulong d0,
                        tcg_target_ulong d1, tcg_target_ulong d2,
                        tcg_target_ulong d3)
{
    TCGLabelPoolData *n = new_pool_alloc(s, 4, rtype, label, addend);
    n->data[0] = d0;
    n->data[1] = d1;
    n->data[2] = d2;
    n->data[3] = d3;
    new_pool_insert(s, n);
}

/* For v256, for 32-bit host.  */
__attribute__((unused))
static void new_pool_l8(TCGContext *s, int rtype, tcg_insn_unit *label,
                        intptr_t addend, tcg_target_ulong d0,
                        tcg_target_ulong d1, tcg_target_ulong d2,
                        tcg_target_ulong d3, tcg_target_ulong d4,
                        tcg_target_ulong d5, tcg_target_ulong d6,
                        tcg_target_ulong d7)
{
    TCGLabelPoolData *n = new_pool_alloc(s, 8, rtype, label, addend);
    n->data[0] = d0;
    n->data[1] = d1;
    n->data[2] = d2;
    n->data[3] = d3;
    n->data[4] = d4;
    n->data[5] = d5;
    n->data[6] = d6;
    n->data[7] = d7;
    new_pool_insert(s, n);
}

/*
 * Generate TB finalization at the end of block
 */

static int tcg_out_ldst_finalize(TCGContext *s)
{
    TCGLabelQemuLdst *lb;

    /* qemu_ld/st slow paths */
    QSIMPLEQ_FOREACH(lb, &s->ldst_labels, next) {
        if (lb->is_ld
            ? !tcg_out_qemu_ld_slow_path(s, lb)
            : !tcg_out_qemu_st_slow_path(s, lb)) {
            return -2;
        }

        /*
         * Test for (pending) buffer overflow.  The assumption is that any
         * one operation beginning below the high water mark cannot overrun
         * the buffer completely.  Thus we can test for overflow after
         * generating code without having to check during generation.
         */
        if (unlikely((void *)s->code_ptr > s->code_gen_highwater)) {
            return -1;
        }
    }
    return 0;
}

static int tcg_out_pool_finalize(TCGContext *s)
{
    TCGLabelPoolData *p = s->pool_labels;
    TCGLabelPoolData *l = NULL;
    void *a;

    if (p == NULL) {
        return 0;
    }

    /*
     * ??? Round up to qemu_icache_linesize, but then do not round
     * again when allocating the next TranslationBlock structure.
     */
    a = (void *)ROUND_UP((uintptr_t)s->code_ptr,
                         sizeof(tcg_target_ulong) * p->nlong);
    tcg_out_nop_fill(s->code_ptr, (tcg_insn_unit *)a - s->code_ptr);
    s->data_gen_ptr = a;

    for (; p != NULL; p = p->next) {
        size_t size = sizeof(tcg_target_ulong) * p->nlong;
        uintptr_t value;

        if (!l || l->nlong != p->nlong || memcmp(l->data, p->data, size)) {
            if (unlikely(a > s->code_gen_highwater)) {
                return -1;
            }
            memcpy(a, p->data, size);
            a += size;
            l = p;
        }

        value = (uintptr_t)tcg_splitwx_to_rx(a) - size;
        if (!patch_reloc(p->label, p->rtype, value, p->addend)) {
            return -2;
        }
    }

    s->code_ptr = a;
    return 0;
}

#define C_PFX1(P, A)                    P##A
#define C_PFX2(P, A, B)                 P##A##_##B
#define C_PFX3(P, A, B, C)              P##A##_##B##_##C
#define C_PFX4(P, A, B, C, D)           P##A##_##B##_##C##_##D
#define C_PFX5(P, A, B, C, D, E)        P##A##_##B##_##C##_##D##_##E
#define C_PFX6(P, A, B, C, D, E, F)     P##A##_##B##_##C##_##D##_##E##_##F

/* Define an enumeration for the various combinations. */

#define C_O0_I1(I1)                     C_PFX1(c_o0_i1_, I1),
#define C_O0_I2(I1, I2)                 C_PFX2(c_o0_i2_, I1, I2),
#define C_O0_I3(I1, I2, I3)             C_PFX3(c_o0_i3_, I1, I2, I3),
#define C_O0_I4(I1, I2, I3, I4)         C_PFX4(c_o0_i4_, I1, I2, I3, I4),

#define C_O1_I1(O1, I1)                 C_PFX2(c_o1_i1_, O1, I1),
#define C_O1_I2(O1, I1, I2)             C_PFX3(c_o1_i2_, O1, I1, I2),
#define C_O1_I3(O1, I1, I2, I3)         C_PFX4(c_o1_i3_, O1, I1, I2, I3),
#define C_O1_I4(O1, I1, I2, I3, I4)     C_PFX5(c_o1_i4_, O1, I1, I2, I3, I4),

#define C_N1_I2(O1, I1, I2)             C_PFX3(c_n1_i2_, O1, I1, I2),
#define C_N1O1_I1(O1, O2, I1)           C_PFX3(c_n1o1_i1_, O1, O2, I1),
#define C_N2_I1(O1, O2, I1)             C_PFX3(c_n2_i1_, O1, O2, I1),

#define C_O2_I1(O1, O2, I1)             C_PFX3(c_o2_i1_, O1, O2, I1),
#define C_O2_I2(O1, O2, I1, I2)         C_PFX4(c_o2_i2_, O1, O2, I1, I2),
#define C_O3_I2(O1, O2, O3, I1, I2)     C_PFX5(c_o3_i2_, O1, O2, O3, I1, I2),
#define C_O2_I3(O1, O2, I1, I2, I3)     C_PFX5(c_o2_i3_, O1, O2, I1, I2, I3),
#define C_O2_I4(O1, O2, I1, I2, I3, I4) C_PFX6(c_o2_i4_, O1, O2, I1, I2, I3, I4),
#define C_N1_O1_I4(O1, O2, I1, I2, I3, I4) C_PFX6(c_n1_o1_i4_, O1, O2, I1, I2, I3, I4),

typedef enum {
    C_Dynamic = -2,
    C_NotImplemented = -1,
#include "tcg-target-con-set.h"
} TCGConstraintSetIndex;

static TCGConstraintSetIndex tcg_target_op_def(TCGOpcode, TCGType, unsigned);

#undef C_O0_I1
#undef C_O0_I2
#undef C_O0_I3
#undef C_O0_I4
#undef C_O1_I1
#undef C_O1_I2
#undef C_O1_I3
#undef C_O1_I4
#undef C_N1_I2
#undef C_N1O1_I1
#undef C_N2_I1
#undef C_O2_I1
#undef C_O2_I2
#undef C_O3_I2
#undef C_O2_I3
#undef C_O2_I4
#undef C_N1_O1_I4

/* Put all of the constraint sets into an array, indexed by the enum. */

typedef struct TCGConstraintSet {
    uint8_t nb_oargs, nb_iargs;
    const char *args_ct_str[TCG_MAX_OP_ARGS];
} TCGConstraintSet;

#define C_O0_I1(I1)                     { 0, 1, { #I1 } },
#define C_O0_I2(I1, I2)                 { 0, 2, { #I1, #I2 } },
#define C_O0_I3(I1, I2, I3)             { 0, 3, { #I1, #I2, #I3 } },
#define C_O0_I4(I1, I2, I3, I4)         { 0, 4, { #I1, #I2, #I3, #I4 } },

#define C_O1_I1(O1, I1)                 { 1, 1, { #O1, #I1 } },
#define C_O1_I2(O1, I1, I2)             { 1, 2, { #O1, #I1, #I2 } },
#define C_O1_I3(O1, I1, I2, I3)         { 1, 3, { #O1, #I1, #I2, #I3 } },
#define C_O1_I4(O1, I1, I2, I3, I4)     { 1, 4, { #O1, #I1, #I2, #I3, #I4 } },

#define C_N1_I2(O1, I1, I2)             { 1, 2, { "&" #O1, #I1, #I2 } },
#define C_N1O1_I1(O1, O2, I1)           { 2, 1, { "&" #O1, #O2, #I1 } },
#define C_N2_I1(O1, O2, I1)             { 2, 1, { "&" #O1, "&" #O2, #I1 } },

#define C_O2_I1(O1, O2, I1)             { 2, 1, { #O1, #O2, #I1 } },
#define C_O2_I2(O1, O2, I1, I2)         { 2, 2, { #O1, #O2, #I1, #I2 } },
#define C_O3_I2(O1, O2, O3, I1, I2)     { 3, 2, { #O1, #O2, #O3, #I1, #I2 } },
#define C_O2_I3(O1, O2, I1, I2, I3)     { 2, 3, { #O1, #O2, #I1, #I2, #I3 } },
#define C_O2_I4(O1, O2, I1, I2, I3, I4) { 2, 4, { #O1, #O2, #I1, #I2, #I3, #I4 } },
#define C_N1_O1_I4(O1, O2, I1, I2, I3, I4) { 2, 4, { "&" #O1, #O2, #I1, #I2, #I3, #I4 } },

static const TCGConstraintSet constraint_sets[] = {
#include "tcg-target-con-set.h"
};

#undef C_O0_I1
#undef C_O0_I2
#undef C_O0_I3
#undef C_O0_I4
#undef C_O1_I1
#undef C_O1_I2
#undef C_O1_I3
#undef C_O1_I4
#undef C_N1_I2
#undef C_N1O1_I1
#undef C_N2_I1
#undef C_O2_I1
#undef C_O2_I2
#undef C_O3_I2
#undef C_O2_I3
#undef C_O2_I4
#undef C_N1_O1_I4

/* Expand the enumerator to be returned from tcg_target_op_def(). */

#define C_O0_I1(I1)                     C_PFX1(c_o0_i1_, I1)
#define C_O0_I2(I1, I2)                 C_PFX2(c_o0_i2_, I1, I2)
#define C_O0_I3(I1, I2, I3)             C_PFX3(c_o0_i3_, I1, I2, I3)
#define C_O0_I4(I1, I2, I3, I4)         C_PFX4(c_o0_i4_, I1, I2, I3, I4)

#define C_O1_I1(O1, I1)                 C_PFX2(c_o1_i1_, O1, I1)
#define C_O1_I2(O1, I1, I2)             C_PFX3(c_o1_i2_, O1, I1, I2)
#define C_O1_I3(O1, I1, I2, I3)         C_PFX4(c_o1_i3_, O1, I1, I2, I3)
#define C_O1_I4(O1, I1, I2, I3, I4)     C_PFX5(c_o1_i4_, O1, I1, I2, I3, I4)

#define C_N1_I2(O1, I1, I2)             C_PFX3(c_n1_i2_, O1, I1, I2)
#define C_N1O1_I1(O1, O2, I1)           C_PFX3(c_n1o1_i1_, O1, O2, I1)
#define C_N2_I1(O1, O2, I1)             C_PFX3(c_n2_i1_, O1, O2, I1)

#define C_O2_I1(O1, O2, I1)             C_PFX3(c_o2_i1_, O1, O2, I1)
#define C_O2_I2(O1, O2, I1, I2)         C_PFX4(c_o2_i2_, O1, O2, I1, I2)
#define C_O3_I2(O1, O2, O3, I1, I2)     C_PFX5(c_o3_i2_, O1, O2, O3, I1, I2)
#define C_O2_I3(O1, O2, I1, I2, I3)     C_PFX5(c_o2_i3_, O1, O2, I1, I2, I3)
#define C_O2_I4(O1, O2, I1, I2, I3, I4) C_PFX6(c_o2_i4_, O1, O2, I1, I2, I3, I4)
#define C_N1_O1_I4(O1, O2, I1, I2, I3, I4) C_PFX6(c_n1_o1_i4_, O1, O2, I1, I2, I3, I4)

/*
 * TCGOutOp is the base class for a set of structures that describe how
 * to generate code for a given TCGOpcode.
 *
 * @static_constraint:
 *   C_NotImplemented: The TCGOpcode is not supported by the backend.
 *   C_Dynamic:        Use @dynamic_constraint to select a constraint set
 *                     based on any of @type, @flags, or host isa.
 *   Otherwise:        The register allocation constrains for the TCGOpcode.
 *
 * Subclasses of TCGOutOp will define a set of output routines that may
 * be used.  Such routines will often be selected by the set of registers
 * and constants that come out of register allocation.  The set of
 * routines that are provided will guide the set of constraints that are
 * legal.  In particular, assume that tcg_optimize() has done its job in
 * swapping commutative operands and folding operations for which all
 * operands are constant.
 */
typedef struct TCGOutOp {
    TCGConstraintSetIndex static_constraint;
    TCGConstraintSetIndex (*dynamic_constraint)(TCGType type, unsigned flags);
} TCGOutOp;

typedef struct TCGOutOpAddSubCarry {
    TCGOutOp base;
    void (*out_rrr)(TCGContext *s, TCGType type,
                    TCGReg a0, TCGReg a1, TCGReg a2);
    void (*out_rri)(TCGContext *s, TCGType type,
                    TCGReg a0, TCGReg a1, tcg_target_long a2);
    void (*out_rir)(TCGContext *s, TCGType type,
                    TCGReg a0, tcg_target_long a1, TCGReg a2);
    void (*out_rii)(TCGContext *s, TCGType type,
                    TCGReg a0, tcg_target_long a1, tcg_target_long a2);
} TCGOutOpAddSubCarry;

typedef struct TCGOutOpBinary {
    TCGOutOp base;
    void (*out_rrr)(TCGContext *s, TCGType type,
                    TCGReg a0, TCGReg a1, TCGReg a2);
    void (*out_rri)(TCGContext *s, TCGType type,
                    TCGReg a0, TCGReg a1, tcg_target_long a2);
} TCGOutOpBinary;

typedef struct TCGOutOpBrcond {
    TCGOutOp base;
    void (*out_rr)(TCGContext *s, TCGType type, TCGCond cond,
                   TCGReg a1, TCGReg a2, TCGLabel *label);
    void (*out_ri)(TCGContext *s, TCGType type, TCGCond cond,
                   TCGReg a1, tcg_target_long a2, TCGLabel *label);
} TCGOutOpBrcond;

typedef struct TCGOutOpBswap {
    TCGOutOp base;
    void (*out_rr)(TCGContext *s, TCGType type,
                   TCGReg a0, TCGReg a1, unsigned flags);
} TCGOutOpBswap;

typedef struct TCGOutOpDeposit {
    TCGOutOp base;
    void (*out_rrr)(TCGContext *s, TCGType type, TCGReg a0, TCGReg a1,
                    TCGReg a2, unsigned ofs, unsigned len);
    void (*out_rri)(TCGContext *s, TCGType type, TCGReg a0, TCGReg a1,
                    tcg_target_long a2, unsigned ofs, unsigned len);
    void (*out_rzr)(TCGContext *s, TCGType type, TCGReg a0,
                    TCGReg a2, unsigned ofs, unsigned len);
} TCGOutOpDeposit;

typedef struct TCGOutOpDivRem {
    TCGOutOp base;
    void (*out_rr01r)(TCGContext *s, TCGType type,
                      TCGReg a0, TCGReg a1, TCGReg a4);
} TCGOutOpDivRem;

typedef struct TCGOutOpExtract {
    TCGOutOp base;
    void (*out_rr)(TCGContext *s, TCGType type, TCGReg a0, TCGReg a1,
                   unsigned ofs, unsigned len);
} TCGOutOpExtract;

typedef struct TCGOutOpExtract2 {
    TCGOutOp base;
    void (*out_rrr)(TCGContext *s, TCGType type, TCGReg a0, TCGReg a1,
                    TCGReg a2, unsigned shr);
} TCGOutOpExtract2;

typedef struct TCGOutOpLoad {
    TCGOutOp base;
    void (*out)(TCGContext *s, TCGType type, TCGReg dest,
                TCGReg base, intptr_t offset);
} TCGOutOpLoad;

typedef struct TCGOutOpMovcond {
    TCGOutOp base;
    void (*out)(TCGContext *s, TCGType type, TCGCond cond,
                TCGReg ret, TCGReg c1, TCGArg c2, bool const_c2,
                TCGArg vt, bool const_vt, TCGArg vf, bool consf_vf);
} TCGOutOpMovcond;

typedef struct TCGOutOpMul2 {
    TCGOutOp base;
    void (*out_rrrr)(TCGContext *s, TCGType type,
                     TCGReg a0, TCGReg a1, TCGReg a2, TCGReg a3);
} TCGOutOpMul2;

typedef struct TCGOutOpQemuLdSt {
    TCGOutOp base;
    void (*out)(TCGContext *s, TCGType type, TCGReg dest,
                TCGReg addr, MemOpIdx oi);
} TCGOutOpQemuLdSt;

typedef struct TCGOutOpQemuLdSt2 {
    TCGOutOp base;
    void (*out)(TCGContext *s, TCGType type, TCGReg dlo, TCGReg dhi,
                TCGReg addr, MemOpIdx oi);
} TCGOutOpQemuLdSt2;

typedef struct TCGOutOpQemuCmpxchg {
    TCGOutOp base;
    void (*out)(TCGContext *s, TCGType type, TCGReg ret, TCGReg addr,
                TCGReg cmpv, TCGReg newv, MemOpIdx oi);
} TCGOutOpQemuCmpxchg;

typedef struct TCGOutOpQemuXadd {
    TCGOutOp base;
    void (*out)(TCGContext *s, TCGType type, TCGReg ret, TCGReg addr,
                TCGReg val, MemOpIdx oi);
} TCGOutOpQemuXadd;

/* The constant argument of INDEX_op_alu_sh: TCGOpcode, shift, count. */
#define TCG_ALU_SH(OPC, SH, N)  ((OPC) << 16 | (SH) << 8 | (N))

typedef struct TCGOutOpAluSh {
    TCGOutOp base;
    void (*out)(TCGContext *s, TCGType type, TCGReg ret, TCGReg a, TCGReg b,
                TCGOpcode opc, TCGOpcode shift, unsigned count);
} TCGOutOpAluSh;

/* ret = a * b + c */
typedef struct TCGOutOpMadd {
    TCGOutOp base;
    void (*out)(TCGContext *s, TCGType type, TCGReg ret, TCGReg a, TCGReg b,
                TCGReg c);
} TCGOutOpMadd;

/* d = a - b, c = a >= b (unsigned), sign of v (if has_v) = signed overflow */
typedef struct TCGOutOpSubFlags {
    TCGOutOp base;
    void (*out)(TCGContext *s, TCGType type, TCGReg d, TCGReg c, TCGReg v,
                bool has_v, TCGReg a, tcg_target_long b, bool const_b);
} TCGOutOpSubFlags;

typedef struct TCGOutOpUnary {
    TCGOutOp base;
    void (*out_rr)(TCGContext *s, TCGType type, TCGReg a0, TCGReg a1);
} TCGOutOpUnary;

typedef struct TCGOutOpSetcond {
    TCGOutOp base;
    void (*out_rrr)(TCGContext *s, TCGType type, TCGCond cond,
                    TCGReg ret, TCGReg a1, TCGReg a2);
    void (*out_rri)(TCGContext *s, TCGType type, TCGCond cond,
                    TCGReg ret, TCGReg a1, tcg_target_long a2);
} TCGOutOpSetcond;

typedef struct TCGOutOpStore {
    TCGOutOp base;
    void (*out_r)(TCGContext *s, TCGType type, TCGReg data,
                  TCGReg base, intptr_t offset);
    void (*out_i)(TCGContext *s, TCGType type, tcg_target_long data,
                  TCGReg base, intptr_t offset);
} TCGOutOpStore;

typedef struct TCGOutOpSubtract {
    TCGOutOp base;
    void (*out_rrr)(TCGContext *s, TCGType type,
                    TCGReg a0, TCGReg a1, TCGReg a2);
    void (*out_rir)(TCGContext *s, TCGType type,
                    TCGReg a0, tcg_target_long a1, TCGReg a2);
} TCGOutOpSubtract;

typedef struct TCGOutOpLea {
    TCGOutOp base;
    void (*out)(TCGContext *s, TCGType type, TCGReg a0, TCGReg a1,
                TCGReg a2, unsigned sh, tcg_target_long imm);
} TCGOutOpLea;

#include "tcg-target.c.inc"

#ifndef CONFIG_TCG_INTERPRETER
/* Validate CPUTLBDescFast placement. */
QEMU_BUILD_BUG_ON((int)(offsetof(CPUNegativeOffsetState, tlb.f[0]) -
                        sizeof(CPUNegativeOffsetState))
                  < MIN_TLB_MASK_TABLE_OFS);
#endif

/*
 * We require these functions for slow-path function calls.
 * Adapt them generically for opcode output.
 */

static void tgen_exts_i32_i64(TCGContext *s, TCGType t, TCGReg a0, TCGReg a1)
{
    tcg_out_exts_i32_i64(s, a0, a1);
}

static const TCGOutOpUnary outop_exts_i32_i64 = {
    .base.static_constraint = C_O1_I1(r, r),
    .out_rr = tgen_exts_i32_i64,
};

static void tgen_extu_i32_i64(TCGContext *s, TCGType t, TCGReg a0, TCGReg a1)
{
    tcg_out_extu_i32_i64(s, a0, a1);
}

static const TCGOutOpUnary outop_extu_i32_i64 = {
    .base.static_constraint = C_O1_I1(r, r),
    .out_rr = tgen_extu_i32_i64,
};

static void tgen_extrl_i64_i32(TCGContext *s, TCGType t, TCGReg a0, TCGReg a1)
{
    tcg_out_extrl_i64_i32(s, a0, a1);
}

static const TCGOutOpUnary outop_extrl_i64_i32 = {
    .base.static_constraint = C_O1_I1(r, r),
    .out_rr = TCG_TARGET_HAS_extr_i64_i32 ? tgen_extrl_i64_i32 : NULL,
};

static const TCGOutOp outop_goto_ptr = {
    .static_constraint = C_O0_I1(r),
};

static const TCGOutOpLoad outop_ld = {
    .base.static_constraint = C_O1_I1(r, r),
    .out = tcg_out_ld,
};

/*
 * Register V as the TCGOutOp for O.
 * This verifies that V is of type T, otherwise give a nice compiler error.
 * This prevents trivial mistakes within each arch/tcg-target.c.inc.
 */
#define OUTOP(O, T, V)  [O] = _Generic(V, T: &V.base)

/* Register allocation descriptions for every TCGOpcode. */
static const TCGOutOp * const all_outop[NB_OPS] = {
#ifdef TCG_TARGET_HAS_alu_sh
    OUTOP(INDEX_op_alu_sh, TCGOutOpAluSh, outop_alu_sh),
#endif
#ifdef TCG_TARGET_HAS_madd
    OUTOP(INDEX_op_madd, TCGOutOpMadd, outop_madd),
#endif
#ifdef TCG_TARGET_HAS_sub_flags
    OUTOP(INDEX_op_sub_c, TCGOutOpSubFlags, outop_sub_c),
    OUTOP(INDEX_op_sub_cv, TCGOutOpSubFlags, outop_sub_cv),
#endif
    OUTOP(INDEX_op_add, TCGOutOpBinary, outop_add),
    /* addc1o is implemented with set_carry + addcio */
    OUTOP(INDEX_op_addc1o, TCGOutOpBinary, outop_addcio),
    OUTOP(INDEX_op_addci, TCGOutOpAddSubCarry, outop_addci),
    OUTOP(INDEX_op_addcio, TCGOutOpBinary, outop_addcio),
    OUTOP(INDEX_op_addco, TCGOutOpBinary, outop_addco),
    OUTOP(INDEX_op_and, TCGOutOpBinary, outop_and),
    OUTOP(INDEX_op_andc, TCGOutOpBinary, outop_andc),
    OUTOP(INDEX_op_brcond, TCGOutOpBrcond, outop_brcond),
    OUTOP(INDEX_op_bswap16, TCGOutOpBswap, outop_bswap16),
    OUTOP(INDEX_op_bswap32, TCGOutOpBswap, outop_bswap32),
    OUTOP(INDEX_op_bswap64, TCGOutOpUnary, outop_bswap64),
    OUTOP(INDEX_op_clz, TCGOutOpBinary, outop_clz),
    OUTOP(INDEX_op_ctpop, TCGOutOpUnary, outop_ctpop),
    OUTOP(INDEX_op_ctz, TCGOutOpBinary, outop_ctz),
    OUTOP(INDEX_op_deposit, TCGOutOpDeposit, outop_deposit),
    OUTOP(INDEX_op_divs, TCGOutOpBinary, outop_divs),
    OUTOP(INDEX_op_divs2, TCGOutOpDivRem, outop_divs2),
    OUTOP(INDEX_op_divu, TCGOutOpBinary, outop_divu),
    OUTOP(INDEX_op_divu2, TCGOutOpDivRem, outop_divu2),
    OUTOP(INDEX_op_eqv, TCGOutOpBinary, outop_eqv),
    OUTOP(INDEX_op_extract, TCGOutOpExtract, outop_extract),
    OUTOP(INDEX_op_extract2, TCGOutOpExtract2, outop_extract2),
    OUTOP(INDEX_op_ext_i32_i64, TCGOutOpUnary, outop_exts_i32_i64),
    OUTOP(INDEX_op_extrh_i64_i32, TCGOutOpUnary, outop_extrh_i64_i32),
    OUTOP(INDEX_op_extrl_i64_i32, TCGOutOpUnary, outop_extrl_i64_i32),
    OUTOP(INDEX_op_extu_i32_i64, TCGOutOpUnary, outop_extu_i32_i64),
    OUTOP(INDEX_op_ld, TCGOutOpLoad, outop_ld),
    OUTOP(INDEX_op_ld8s, TCGOutOpLoad, outop_ld8s),
    OUTOP(INDEX_op_ld8u, TCGOutOpLoad, outop_ld8u),
    OUTOP(INDEX_op_ld16s, TCGOutOpLoad, outop_ld16s),
    OUTOP(INDEX_op_ld16u, TCGOutOpLoad, outop_ld16u),
    OUTOP(INDEX_op_ld32s, TCGOutOpLoad, outop_ld32s),
    OUTOP(INDEX_op_ld32u, TCGOutOpLoad, outop_ld32u),
    OUTOP(INDEX_op_lea, TCGOutOpLea, outop_lea),
    OUTOP(INDEX_op_movcond, TCGOutOpMovcond, outop_movcond),
    OUTOP(INDEX_op_mul, TCGOutOpBinary, outop_mul),
    OUTOP(INDEX_op_muls2, TCGOutOpMul2, outop_muls2),
    OUTOP(INDEX_op_mulsh, TCGOutOpBinary, outop_mulsh),
    OUTOP(INDEX_op_mulu2, TCGOutOpMul2, outop_mulu2),
    OUTOP(INDEX_op_muluh, TCGOutOpBinary, outop_muluh),
    OUTOP(INDEX_op_nand, TCGOutOpBinary, outop_nand),
    OUTOP(INDEX_op_neg, TCGOutOpUnary, outop_neg),
    OUTOP(INDEX_op_negsetcond, TCGOutOpSetcond, outop_negsetcond),
    OUTOP(INDEX_op_nor, TCGOutOpBinary, outop_nor),
    OUTOP(INDEX_op_not, TCGOutOpUnary, outop_not),
    OUTOP(INDEX_op_or, TCGOutOpBinary, outop_or),
    OUTOP(INDEX_op_orc, TCGOutOpBinary, outop_orc),
#ifdef TCG_TARGET_HAS_qemu_cmpxchg_op
    OUTOP(INDEX_op_qemu_cmpxchg, TCGOutOpQemuCmpxchg, outop_qemu_cmpxchg),
#endif
#ifdef TCG_TARGET_HAS_qemu_xadd_op
    OUTOP(INDEX_op_qemu_xadd, TCGOutOpQemuXadd, outop_qemu_xadd),
#endif
    OUTOP(INDEX_op_qemu_ld, TCGOutOpQemuLdSt, outop_qemu_ld),
    OUTOP(INDEX_op_qemu_ld2, TCGOutOpQemuLdSt2, outop_qemu_ld2),
    OUTOP(INDEX_op_qemu_st, TCGOutOpQemuLdSt, outop_qemu_st),
    OUTOP(INDEX_op_qemu_st2, TCGOutOpQemuLdSt2, outop_qemu_st2),
    OUTOP(INDEX_op_rems, TCGOutOpBinary, outop_rems),
    OUTOP(INDEX_op_remu, TCGOutOpBinary, outop_remu),
    OUTOP(INDEX_op_revbit8, TCGOutOpUnary, outop_revbit8),
    OUTOP(INDEX_op_revbit32, TCGOutOpBswap, outop_revbit32),
    OUTOP(INDEX_op_revbit64, TCGOutOpUnary, outop_revbit64),
    OUTOP(INDEX_op_rotl, TCGOutOpBinary, outop_rotl),
    OUTOP(INDEX_op_rotr, TCGOutOpBinary, outop_rotr),
    OUTOP(INDEX_op_sar, TCGOutOpBinary, outop_sar),
    OUTOP(INDEX_op_setcond, TCGOutOpSetcond, outop_setcond),
    OUTOP(INDEX_op_sextract, TCGOutOpExtract, outop_sextract),
    OUTOP(INDEX_op_shl, TCGOutOpBinary, outop_shl),
    OUTOP(INDEX_op_shr, TCGOutOpBinary, outop_shr),
    OUTOP(INDEX_op_smax, TCGOutOpBinary, outop_smax),
    OUTOP(INDEX_op_smin, TCGOutOpBinary, outop_smin),
    OUTOP(INDEX_op_st, TCGOutOpStore, outop_st),
    OUTOP(INDEX_op_st8, TCGOutOpStore, outop_st8),
    OUTOP(INDEX_op_st16, TCGOutOpStore, outop_st16),
    OUTOP(INDEX_op_st32, TCGOutOpStore, outop_st),
    OUTOP(INDEX_op_sub, TCGOutOpSubtract, outop_sub),
    /* subb1o is implemented with set_borrow + subbio */
    OUTOP(INDEX_op_subb1o, TCGOutOpAddSubCarry, outop_subbio),
    OUTOP(INDEX_op_subbi, TCGOutOpAddSubCarry, outop_subbi),
    OUTOP(INDEX_op_subbio, TCGOutOpAddSubCarry, outop_subbio),
    OUTOP(INDEX_op_subbo, TCGOutOpAddSubCarry, outop_subbo),
    OUTOP(INDEX_op_umax, TCGOutOpBinary, outop_umax),
    OUTOP(INDEX_op_umin, TCGOutOpBinary, outop_umin),
    OUTOP(INDEX_op_xor, TCGOutOpBinary, outop_xor),

    [INDEX_op_goto_ptr] = &outop_goto_ptr,
};

#undef OUTOP

/*
 * All TCG threads except the parent (i.e. the one that called tcg_context_init
 * and registered the target's TCG globals) must register with this function
 * before initiating translation.
 *
 * In user-mode we just point tcg_ctx to tcg_init_ctx. See the documentation
 * of tcg_region_init() for the reasoning behind this.
 *
 * In system-mode each caller registers its context in tcg_ctxs[]. Note that in
 * system-mode tcg_ctxs[] does not track tcg_ctx_init, since the initial context
 * is not used anymore for translation once this function is called.
 *
 * Not tracking tcg_init_ctx in tcg_ctxs[] in system-mode keeps code that
 * iterates over the array (e.g. tcg_code_size() the same for both system/user
 * modes.
 */
#ifdef CONFIG_USER_ONLY
void tcg_register_thread(void)
{
    tcg_ctx = &tcg_init_ctx;
}
#else
void tcg_register_thread(void)
{
    TCGContext *s = g_malloc(sizeof(*s));
    unsigned int i, n;

    *s = tcg_init_ctx;

    /* Relink mem_base.  */
    for (i = 0, n = tcg_init_ctx.nb_globals; i < n; ++i) {
        if (tcg_init_ctx.temps[i].mem_base) {
            ptrdiff_t b = tcg_init_ctx.temps[i].mem_base - tcg_init_ctx.temps;
            tcg_debug_assert(b >= 0 && b < n);
            s->temps[i].mem_base = &s->temps[b];
        }
    }

    /* Claim an entry in tcg_ctxs */
    n = qatomic_fetch_inc(&tcg_cur_ctxs);
    g_assert(n < tcg_max_ctxs);
    qatomic_set(&tcg_ctxs[n], s);

    if (n > 0) {
        tcg_region_thread_initial_alloc(s);
    }

    tcg_ctx = s;
}
#endif /* !CONFIG_USER_ONLY */

/* pool based memory allocation */
void *tcg_malloc_internal(TCGContext *s, int size)
{
    TCGPool *p;
    int pool_size;

    if (size > TCG_POOL_CHUNK_SIZE) {
        /* big malloc: insert a new pool (XXX: could optimize) */
        p = g_malloc(sizeof(TCGPool) + size);
        p->size = size;
        p->next = s->pool_first_large;
        s->pool_first_large = p;
        return p->data;
    } else {
        p = s->pool_current;
        if (!p) {
            p = s->pool_first;
            if (!p) {
                goto new_pool;
            }
        } else {
            if (!p->next) {
            new_pool:
                pool_size = TCG_POOL_CHUNK_SIZE;
                p = g_malloc(sizeof(TCGPool) + pool_size);
                p->size = pool_size;
                p->next = NULL;
                if (s->pool_current) {
                    s->pool_current->next = p;
                } else {
                    s->pool_first = p;
                }
            } else {
                p = p->next;
            }
        }
    }
    s->pool_current = p;
    s->pool_cur = (uintptr_t)p->data + size;
    s->pool_end = (uintptr_t)p->data + p->size;
    return p->data;
}

void tcg_pool_reset(TCGContext *s)
{
    TCGPool *p, *t;
    for (p = s->pool_first_large; p; p = t) {
        t = p->next;
        g_free(p);
    }
    s->pool_first_large = NULL;
    s->pool_cur = s->pool_end = 0;
    s->pool_current = NULL;
}

/*
 * Create TCGHelperInfo structures for "tcg/tcg-ldst.h" functions,
 * akin to what "exec/helper-tcg.h" does with DEF_HELPER_FLAGS_N.
 * We only use these for layout in tcg_out_ld_helper_ret and
 * tcg_out_st_helper_args, and share them between several of
 * the helpers, with the end result that it's easier to build manually.
 */

#define dh_typecode_ttl  dh_typecode_i64

static TCGHelperInfo info_helper_ld32_mmu = {
    .flags = TCG_CALL_NO_WG,
    .typemask = dh_typemask(ttl, 0)  /* return tcg_target_ulong */
              | dh_typemask(env, 1)
              | dh_typemask(i64, 2)  /* uint64_t addr */
              | dh_typemask(i32, 3)  /* unsigned oi */
              | dh_typemask(ptr, 4)  /* uintptr_t ra */
};

static TCGHelperInfo info_helper_ld64_mmu = {
    .flags = TCG_CALL_NO_WG,
    .typemask = dh_typemask(i64, 0)  /* return uint64_t */
              | dh_typemask(env, 1)
              | dh_typemask(i64, 2)  /* uint64_t addr */
              | dh_typemask(i32, 3)  /* unsigned oi */
              | dh_typemask(ptr, 4)  /* uintptr_t ra */
};

static TCGHelperInfo info_helper_ld128_mmu = {
    .flags = TCG_CALL_NO_WG,
    .typemask = dh_typemask(i128, 0) /* return Int128 */
              | dh_typemask(env, 1)
              | dh_typemask(i64, 2)  /* uint64_t addr */
              | dh_typemask(i32, 3)  /* unsigned oi */
              | dh_typemask(ptr, 4)  /* uintptr_t ra */
};

static TCGHelperInfo info_helper_st32_mmu = {
    .flags = TCG_CALL_NO_WG,
    .typemask = dh_typemask(void, 0)
              | dh_typemask(env, 1)
              | dh_typemask(i64, 2)  /* uint64_t addr */
              | dh_typemask(i32, 3)  /* uint32_t data */
              | dh_typemask(i32, 4)  /* unsigned oi */
              | dh_typemask(ptr, 5)  /* uintptr_t ra */
};

static TCGHelperInfo info_helper_st64_mmu = {
    .flags = TCG_CALL_NO_WG,
    .typemask = dh_typemask(void, 0)
              | dh_typemask(env, 1)
              | dh_typemask(i64, 2)  /* uint64_t addr */
              | dh_typemask(i64, 3)  /* uint64_t data */
              | dh_typemask(i32, 4)  /* unsigned oi */
              | dh_typemask(ptr, 5)  /* uintptr_t ra */
};

static TCGHelperInfo info_helper_st128_mmu = {
    .flags = TCG_CALL_NO_WG,
    .typemask = dh_typemask(void, 0)
              | dh_typemask(env, 1)
              | dh_typemask(i64, 2)  /* uint64_t addr */
              | dh_typemask(i128, 3) /* Int128 data */
              | dh_typemask(i32, 4)  /* unsigned oi */
              | dh_typemask(ptr, 5)  /* uintptr_t ra */
};

#ifdef CONFIG_TCG_INTERPRETER
static ffi_type *typecode_to_ffi(int argmask)
{
    /*
     * libffi does not support __int128_t, so we have forced Int128
     * to use the structure definition instead of the builtin type.
     */
    static ffi_type *ffi_type_i128_elements[3] = {
        &ffi_type_uint64,
        &ffi_type_uint64,
        NULL
    };
    static ffi_type ffi_type_i128 = {
        .size = 16,
        .alignment = __alignof__(Int128),
        .type = FFI_TYPE_STRUCT,
        .elements = ffi_type_i128_elements,
    };

    switch (argmask) {
    case dh_typecode_void:
        return &ffi_type_void;
    case dh_typecode_i32:
        return &ffi_type_uint32;
    case dh_typecode_s32:
        return &ffi_type_sint32;
    case dh_typecode_i64:
        return &ffi_type_uint64;
    case dh_typecode_s64:
        return &ffi_type_sint64;
    case dh_typecode_ptr:
        return &ffi_type_pointer;
    case dh_typecode_i128:
        return &ffi_type_i128;
    }
    g_assert_not_reached();
}

static ffi_cif *init_ffi_layout(TCGHelperInfo *info)
{
    unsigned typemask = info->typemask;
    struct {
        ffi_cif cif;
        ffi_type *args[];
    } *ca;
    ffi_status status;
    int nargs;

    /* Ignoring the return type, find the last non-zero field. */
    nargs = 32 - clz32(typemask >> 3);
    nargs = DIV_ROUND_UP(nargs, 3);
    assert(nargs <= MAX_CALL_IARGS);

    ca = g_malloc0(sizeof(*ca) + nargs * sizeof(ffi_type *));
    ca->cif.rtype = typecode_to_ffi(typemask & 7);
    ca->cif.nargs = nargs;

    if (nargs != 0) {
        ca->cif.arg_types = ca->args;
        for (int j = 0; j < nargs; ++j) {
            int typecode = extract32(typemask, (j + 1) * 3, 3);
            ca->args[j] = typecode_to_ffi(typecode);
        }
    }

    status = ffi_prep_cif(&ca->cif, FFI_DEFAULT_ABI, nargs,
                          ca->cif.rtype, ca->cif.arg_types);
    assert(status == FFI_OK);

    return &ca->cif;
}

#define HELPER_INFO_INIT(I)      (&(I)->cif)
#define HELPER_INFO_INIT_VAL(I)  init_ffi_layout(I)
#else
#define HELPER_INFO_INIT(I)      (&(I)->init)
#define HELPER_INFO_INIT_VAL(I)  1
#endif /* CONFIG_TCG_INTERPRETER */

static inline bool arg_slot_reg_p(unsigned arg_slot)
{
    /*
     * Split the sizeof away from the comparison to avoid Werror from
     * "unsigned < 0 is always false", when iarg_regs is empty.
     */
    unsigned nreg = ARRAY_SIZE(tcg_target_call_iarg_regs);
    return arg_slot < nreg;
}

static inline int arg_slot_stk_ofs(unsigned arg_slot)
{
    unsigned max = TCG_STATIC_CALL_ARGS_SIZE / sizeof(tcg_target_long);
    unsigned stk_slot = arg_slot - ARRAY_SIZE(tcg_target_call_iarg_regs);

    tcg_debug_assert(stk_slot < max);
    return TCG_TARGET_CALL_STACK_OFFSET + stk_slot * sizeof(tcg_target_long);
}

typedef struct TCGCumulativeArgs {
    int arg_idx;                /* tcg_gen_callN args[] */
    int info_in_idx;            /* TCGHelperInfo in[] */
    int arg_slot;               /* regs+stack slot */
    int ref_slot;               /* stack slots for references */
} TCGCumulativeArgs;

static void layout_arg_even(TCGCumulativeArgs *cum)
{
    cum->arg_slot += cum->arg_slot & 1;
}

static void layout_arg_1(TCGCumulativeArgs *cum, TCGHelperInfo *info,
                         TCGCallArgumentKind kind)
{
    TCGCallArgumentLoc *loc = &info->in[cum->info_in_idx];

    *loc = (TCGCallArgumentLoc){
        .kind = kind,
        .arg_idx = cum->arg_idx,
        .arg_slot = cum->arg_slot,
    };
    cum->info_in_idx++;
    cum->arg_slot++;
}

static void layout_arg_normal_n(TCGCumulativeArgs *cum,
                                TCGHelperInfo *info, int n)
{
    TCGCallArgumentLoc *loc = &info->in[cum->info_in_idx];

    for (int i = 0; i < n; ++i) {
        /* Layout all using the same arg_idx, adjusting the subindex. */
        loc[i] = (TCGCallArgumentLoc){
            .kind = TCG_CALL_ARG_NORMAL,
            .arg_idx = cum->arg_idx,
            .tmp_subindex = i,
            .arg_slot = cum->arg_slot + i,
        };
    }
    cum->info_in_idx += n;
    cum->arg_slot += n;
}

static void layout_arg_by_ref(TCGCumulativeArgs *cum, TCGHelperInfo *info)
{
    TCGCallArgumentLoc *loc = &info->in[cum->info_in_idx];
    int n = 128 / TCG_TARGET_REG_BITS;

    /* The first subindex carries the pointer. */
    layout_arg_1(cum, info, TCG_CALL_ARG_BY_REF);

    /*
     * The callee is allowed to clobber memory associated with
     * structure pass by-reference.  Therefore we must make copies.
     * Allocate space from "ref_slot", which will be adjusted to
     * follow the parameters on the stack.
     */
    loc[0].ref_slot = cum->ref_slot;

    /*
     * Subsequent words also go into the reference slot, but
     * do not accumulate into the regular arguments.
     */
    for (int i = 1; i < n; ++i) {
        loc[i] = (TCGCallArgumentLoc){
            .kind = TCG_CALL_ARG_BY_REF_N,
            .arg_idx = cum->arg_idx,
            .tmp_subindex = i,
            .ref_slot = cum->ref_slot + i,
        };
    }
    cum->info_in_idx += n - 1;  /* i=0 accounted for in layout_arg_1 */
    cum->ref_slot += n;
}

static void init_call_layout(TCGHelperInfo *info)
{
    int max_reg_slots = ARRAY_SIZE(tcg_target_call_iarg_regs);
    int max_stk_slots = TCG_STATIC_CALL_ARGS_SIZE / sizeof(tcg_target_long);
    unsigned typemask = info->typemask;
    unsigned typecode;
    TCGCumulativeArgs cum = { };

    /*
     * Parse and place any function return value.
     */
    typecode = typemask & 7;
    switch (typecode) {
    case dh_typecode_void:
        info->nr_out = 0;
        break;
    case dh_typecode_i32:
    case dh_typecode_s32:
    case dh_typecode_i64:
    case dh_typecode_s64:
    case dh_typecode_ptr:
        info->nr_out = 1;
        info->out_kind = TCG_CALL_RET_NORMAL;
        break;
    case dh_typecode_i128:
        info->nr_out = 128 / TCG_TARGET_REG_BITS;
        info->out_kind = TCG_TARGET_CALL_RET_I128;
        switch (TCG_TARGET_CALL_RET_I128) {
        case TCG_CALL_RET_NORMAL:
            /* Query the last register now to trigger any assert early. */
            tcg_target_call_oarg_reg(info->out_kind, info->nr_out - 1);
            break;
        case TCG_CALL_RET_BY_VEC:
            /* Query the single register now to trigger any assert early. */
            tcg_target_call_oarg_reg(TCG_CALL_RET_BY_VEC, 0);
            break;
        case TCG_CALL_RET_BY_REF:
            /*
             * Allocate the first argument to the output.
             * We don't need to store this anywhere, just make it
             * unavailable for use in the input loop below.
             */
            cum.arg_slot = 1;
            break;
        default:
            qemu_build_not_reached();
        }
        break;
    default:
        g_assert_not_reached();
    }

    /*
     * Parse and place function arguments.
     */
    for (typemask >>= 3; typemask; typemask >>= 3, cum.arg_idx++) {
        TCGCallArgumentKind kind;
        TCGType type;

        typecode = typemask & 7;
        switch (typecode) {
        case dh_typecode_i32:
        case dh_typecode_s32:
            type = TCG_TYPE_I32;
            break;
        case dh_typecode_i64:
        case dh_typecode_s64:
            type = TCG_TYPE_I64;
            break;
        case dh_typecode_ptr:
            type = TCG_TYPE_PTR;
            break;
        case dh_typecode_i128:
            type = TCG_TYPE_I128;
            break;
        default:
            g_assert_not_reached();
        }

        switch (type) {
        case TCG_TYPE_I32:
            switch (TCG_TARGET_CALL_ARG_I32) {
            case TCG_CALL_ARG_EVEN:
                layout_arg_even(&cum);
                /* fall through */
            case TCG_CALL_ARG_NORMAL:
                layout_arg_1(&cum, info, TCG_CALL_ARG_NORMAL);
                break;
            case TCG_CALL_ARG_EXTEND:
                kind = TCG_CALL_ARG_EXTEND_U + (typecode & 1);
                layout_arg_1(&cum, info, kind);
                break;
            default:
                qemu_build_not_reached();
            }
            break;

        case TCG_TYPE_I64:
            switch (TCG_TARGET_CALL_ARG_I64) {
            case TCG_CALL_ARG_EVEN:
                layout_arg_even(&cum);
                /* fall through */
            case TCG_CALL_ARG_NORMAL:
                layout_arg_1(&cum, info, TCG_CALL_ARG_NORMAL);
                break;
            default:
                qemu_build_not_reached();
            }
            break;

        case TCG_TYPE_I128:
            switch (TCG_TARGET_CALL_ARG_I128) {
            case TCG_CALL_ARG_EVEN:
                layout_arg_even(&cum);
                /* fall through */
            case TCG_CALL_ARG_NORMAL:
                layout_arg_normal_n(&cum, info, 128 / TCG_TARGET_REG_BITS);
                break;
            case TCG_CALL_ARG_BY_REF:
                layout_arg_by_ref(&cum, info);
                break;
            default:
                qemu_build_not_reached();
            }
            break;

        default:
            g_assert_not_reached();
        }
    }
    info->nr_in = cum.info_in_idx;

    /* Validate that we didn't overrun the input array. */
    assert(cum.info_in_idx <= ARRAY_SIZE(info->in));
    /* Validate the backend has enough argument space. */
    assert(cum.arg_slot <= max_reg_slots + max_stk_slots);

    /*
     * Relocate the "ref_slot" area to the end of the parameters.
     * Minimizing this stack offset helps code size for x86,
     * which has a signed 8-bit offset encoding.
     */
    if (cum.ref_slot != 0) {
        int ref_base = 0;

        if (cum.arg_slot > max_reg_slots) {
            int align = __alignof(Int128) / sizeof(tcg_target_long);

            ref_base = cum.arg_slot - max_reg_slots;
            if (align > 1) {
                ref_base = ROUND_UP(ref_base, align);
            }
        }
        assert(ref_base + cum.ref_slot <= max_stk_slots);
        ref_base += max_reg_slots;

        if (ref_base != 0) {
            for (int i = cum.info_in_idx - 1; i >= 0; --i) {
                TCGCallArgumentLoc *loc = &info->in[i];
                switch (loc->kind) {
                case TCG_CALL_ARG_BY_REF:
                case TCG_CALL_ARG_BY_REF_N:
                    loc->ref_slot += ref_base;
                    break;
                default:
                    break;
                }
            }
        }
    }
}

static int indirect_reg_alloc_order[ARRAY_SIZE(tcg_target_reg_alloc_order)];
static void process_constraint_sets(void);
static TCGTemp *tcg_global_reg_new_internal(TCGContext *s, TCGType type,
                                            TCGReg reg, const char *name);

static void tcg_context_init(unsigned max_threads)
{
    TCGContext *s = &tcg_init_ctx;
    int n, i;
    TCGTemp *ts;

    memset(s, 0, sizeof(*s));
    s->nb_globals = 0;

    init_call_layout(&info_helper_ld32_mmu);
    init_call_layout(&info_helper_ld64_mmu);
    init_call_layout(&info_helper_ld128_mmu);
    init_call_layout(&info_helper_st32_mmu);
    init_call_layout(&info_helper_st64_mmu);
    init_call_layout(&info_helper_st128_mmu);

    tcg_target_init(s);
    process_constraint_sets();

    /* Reverse the order of the saved registers, assuming they're all at
       the start of tcg_target_reg_alloc_order.  */
    for (n = 0; n < ARRAY_SIZE(tcg_target_reg_alloc_order); ++n) {
        int r = tcg_target_reg_alloc_order[n];
        if (tcg_regset_test_reg(tcg_target_call_clobber_regs, r)) {
            break;
        }
    }
    for (i = 0; i < n; ++i) {
        indirect_reg_alloc_order[i] = tcg_target_reg_alloc_order[n - 1 - i];
    }
    for (; i < ARRAY_SIZE(tcg_target_reg_alloc_order); ++i) {
        indirect_reg_alloc_order[i] = tcg_target_reg_alloc_order[i];
    }

    tcg_ctx = s;
    /*
     * In user-mode we simply share the init context among threads, since we
     * use a single region. See the documentation tcg_region_init() for the
     * reasoning behind this.
     * In system-mode we will have at most max_threads TCG threads.
     */
#ifdef CONFIG_USER_ONLY
    tcg_ctxs = &tcg_ctx;
    tcg_cur_ctxs = 1;
    tcg_max_ctxs = 1;
#else
    tcg_max_ctxs = max_threads;
    tcg_ctxs = g_new0(TCGContext *, max_threads);
#endif

    tcg_debug_assert(!tcg_regset_test_reg(s->reserved_regs, TCG_AREG0));
    ts = tcg_global_reg_new_internal(s, TCG_TYPE_PTR, TCG_AREG0, "env");
    tcg_env = temp_tcgv_ptr(ts);
}

void tcg_init(size_t tb_size, int splitwx, unsigned max_threads)
{
    tcg_context_init(max_threads);
    tcg_region_init(tb_size, splitwx, max_threads);
}

/*
 * Allocate TBs at the end of the region, like their search data, so that the
 * code of one TB follows that of another.  If the host needs a TB to be near
 * its code, allocate it right before that, making sure that TBs and code are
 * on different cache lines.
 */
TranslationBlock *tcg_tb_alloc(TCGContext *s)
{
    uintptr_t align = qemu_icache_linesize;
    TranslationBlock *tb;
    void *next, *highwater;

    while (1) {
        tb = (void *)ROUND_UP((uintptr_t)s->code_gen_ptr, align);
        highwater = s->code_gen_highwater;

        /*
         * Note that code_gen_ptr can be NULL after vCPU hotplug.
         * See tcg_region_thread_initial_alloc.
         */
        if (tb) {
            if (TCG_TARGET_HAS_far_tb) {
                next = tb;
                tb = highwater + TCG_HIGHWATER - sizeof(*tb);
                tb = (void *)ROUND_DOWN((uintptr_t)tb, align);
                highwater = (void *)tb - TCG_HIGHWATER;
            } else {
                next = (void *)ROUND_UP((uintptr_t)(tb + 1), align);
            }
            if (next <= highwater) {
                qatomic_set(&s->code_gen_highwater, highwater);
                qatomic_set(&s->code_gen_ptr, next);
                return tb;
            }
        }
        if (!tcg_region_alloc(s)) {
            return NULL;
        }
    }
}

void tcg_prologue_init(void)
{
    TCGContext *s = tcg_ctx;
    size_t prologue_size;

    s->code_ptr = s->code_gen_ptr;
    s->code_buf = s->code_gen_ptr;
    s->data_gen_ptr = NULL;

#ifndef CONFIG_TCG_INTERPRETER
    tcg_qemu_tb_exec = (tcg_prologue_fn *)tcg_splitwx_to_rx(s->code_ptr);
#endif

    s->pool_labels = NULL;

    qemu_thread_jit_write();
    /* Generate the prologue.  */
    tcg_target_qemu_prologue(s);

    /* Allow the prologue to put e.g. guest_base into a pool entry.  */
    {
        int result = tcg_out_pool_finalize(s);
        tcg_debug_assert(result == 0);
    }

    prologue_size = tcg_current_code_size(s);
    perf_report_prologue(s->code_gen_ptr, prologue_size);

#ifndef CONFIG_TCG_INTERPRETER
    flush_idcache_range((uintptr_t)tcg_splitwx_to_rx(s->code_buf),
                        (uintptr_t)s->code_buf, prologue_size);
#endif

    if (qemu_loglevel_mask(CPU_LOG_TB_OUT_ASM)) {
        FILE *logfile = qemu_log_trylock();
        if (logfile) {
            fprintf(logfile, "PROLOGUE: [size=%zu]\n", prologue_size);
            if (s->data_gen_ptr) {
                size_t code_size = s->data_gen_ptr - s->code_gen_ptr;
                size_t data_size = prologue_size - code_size;
                size_t i;

                disas(logfile, s->code_gen_ptr, code_size);

                for (i = 0; i < data_size; i += sizeof(tcg_target_ulong)) {
                    if (sizeof(tcg_target_ulong) == 8) {
                        fprintf(logfile,
                                "0x%08" PRIxPTR ":  .quad  0x%016" PRIx64 "\n",
                                (uintptr_t)s->data_gen_ptr + i,
                                *(uint64_t *)(s->data_gen_ptr + i));
                    } else {
                        fprintf(logfile,
                                "0x%08" PRIxPTR ":  .long  0x%08x\n",
                                (uintptr_t)s->data_gen_ptr + i,
                                *(uint32_t *)(s->data_gen_ptr + i));
                    }
                }
            } else {
                disas(logfile, s->code_gen_ptr, prologue_size);
            }
            fprintf(logfile, "\n");
            qemu_log_unlock(logfile);
        }
    }

#ifndef CONFIG_TCG_INTERPRETER
    /*
     * Assert that goto_ptr is implemented completely, setting an epilogue.
     * For tci, we use NULL as the signal to return from the interpreter,
     * so skip this check.
     */
    tcg_debug_assert(tcg_code_gen_epilogue != NULL);
#endif

    tcg_region_prologue_set(s);
}

void tcg_func_start(TCGContext *s)
{
    tcg_pool_reset(s);
    s->nb_temps = s->nb_globals;

    /* No temps have been previously allocated for size or locality.  */
    tcg_temp_ebb_reset_freed(s);

    /* No constant temps have been previously allocated. */
    for (int i = 0; i < TCG_TYPE_COUNT; ++i) {
        if (s->const_table[i]) {
            g_hash_table_remove_all(s->const_table[i]);
        }
    }

    s->nb_ops = 0;
    s->nb_labels = 0;
    s->current_frame_offset = s->frame_start;

#ifdef CONFIG_DEBUG_TCG
    s->goto_tb_issue_mask = 0;
#endif
#ifdef TCG_TARGET_HAS_loop_tb
    s->loop_op = NULL;
#endif

    QTAILQ_INIT(&s->ops);
    QTAILQ_INIT(&s->free_ops);
    s->emit_before_op = NULL;
    QSIMPLEQ_INIT(&s->labels);

    tcg_debug_assert(s->addr_type <= TCG_TYPE_REG);
}

static TCGTemp *tcg_temp_alloc(TCGContext *s)
{
    int n = s->nb_temps++;

    if (n >= TCG_MAX_TEMPS) {
        tcg_raise_tb_overflow(s);
    }
    return memset(&s->temps[n], 0, sizeof(TCGTemp));
}

static TCGTemp *tcg_global_alloc(TCGContext *s)
{
    TCGTemp *ts;

    tcg_debug_assert(s->nb_globals == s->nb_temps);
    tcg_debug_assert(s->nb_globals < TCG_MAX_TEMPS);
    s->nb_globals++;
    ts = tcg_temp_alloc(s);
    ts->kind = TEMP_GLOBAL;

    return ts;
}

static TCGTemp *tcg_global_reg_new_internal(TCGContext *s, TCGType type,
                                            TCGReg reg, const char *name)
{
    TCGTemp *ts = tcg_global_alloc(s);

    ts->base_type = type;
    ts->type = type;
    ts->kind = TEMP_FIXED;
    ts->reg = reg;
    ts->name = name;
    tcg_regset_set_reg(s->reserved_regs, reg);

    return ts;
}

void tcg_set_frame(TCGContext *s, TCGReg reg, intptr_t start, intptr_t size)
{
    s->frame_start = start;
    s->frame_end = start + size;
    s->frame_temp
        = tcg_global_reg_new_internal(s, TCG_TYPE_PTR, reg, "_frame");
}

static TCGTemp *tcg_global_mem_new_internal(TCGv_ptr base, intptr_t offset,
                                            const char *name, TCGType type)
{
    TCGContext *s = tcg_ctx;
    TCGTemp *base_ts = tcgv_ptr_temp(base);
    TCGTemp *ts = tcg_global_alloc(s);
    int indirect_reg = 0;

    switch (base_ts->kind) {
    case TEMP_FIXED:
        break;
    case TEMP_GLOBAL:
        /* We do not support double-indirect registers.  */
        tcg_debug_assert(!base_ts->indirect_reg);
        base_ts->indirect_base = 1;
        s->nb_indirects += 1;
        indirect_reg = 1;
        break;
    default:
        g_assert_not_reached();
    }

    ts->base_type = type;
    ts->type = type;
    ts->indirect_reg = indirect_reg;
    ts->mem_allocated = 1;
    ts->mem_base = base_ts;
    ts->mem_offset = offset;
    ts->name = name;
    return ts;
}

TCGv_i32 tcg_global_mem_new_i32(TCGv_ptr reg, intptr_t off, const char *name)
{
    TCGTemp *ts = tcg_global_mem_new_internal(reg, off, name, TCG_TYPE_I32);
    return temp_tcgv_i32(ts);
}

TCGv_i64 tcg_global_mem_new_i64(TCGv_ptr reg, intptr_t off, const char *name)
{
    TCGTemp *ts = tcg_global_mem_new_internal(reg, off, name, TCG_TYPE_I64);
    return temp_tcgv_i64(ts);
}

TCGv_ptr tcg_global_mem_new_ptr(TCGv_ptr reg, intptr_t off, const char *name)
{
    TCGTemp *ts = tcg_global_mem_new_internal(reg, off, name, TCG_TYPE_PTR);
    return temp_tcgv_ptr(ts);
}

TCGTemp *tcg_temp_new_internal(TCGType type, TCGTempKind kind)
{
    TCGContext *s = tcg_ctx;
    TCGTemp *ts;
    int n;

    if (kind == TEMP_EBB) {
        int idx = find_first_bit(s->free_temps[type].l, TCG_MAX_TEMPS);

        if (idx < TCG_MAX_TEMPS) {
            /* There is already an available temp with the right type.  */
            clear_bit(idx, s->free_temps[type].l);

            ts = &s->temps[idx];
            ts->temp_allocated = 1;
            tcg_debug_assert(ts->base_type == type);
            tcg_debug_assert(ts->kind == kind);
            return ts;
        }
    } else {
        tcg_debug_assert(kind == TEMP_TB);
    }

    switch (type) {
    case TCG_TYPE_I32:
    case TCG_TYPE_I64:
    case TCG_TYPE_V64:
    case TCG_TYPE_V128:
    case TCG_TYPE_V256:
        n = 1;
        break;
    case TCG_TYPE_I128:
        n = 128 / TCG_TARGET_REG_BITS;
        break;
    default:
        g_assert_not_reached();
    }

    ts = tcg_temp_alloc(s);
    ts->base_type = type;
    ts->temp_allocated = 1;
    ts->kind = kind;

    if (n == 1) {
        ts->type = type;
    } else {
        ts->type = TCG_TYPE_REG;

        for (int i = 1; i < n; ++i) {
            TCGTemp *ts2 = tcg_temp_alloc(s);

            tcg_debug_assert(ts2 == ts + i);
            ts2->base_type = type;
            ts2->type = TCG_TYPE_REG;
            ts2->temp_allocated = 1;
            ts2->temp_subindex = i;
            ts2->kind = kind;
        }
    }
    return ts;
}

TCGv_i32 tcg_temp_new_i32(void)
{
    return temp_tcgv_i32(tcg_temp_new_internal(TCG_TYPE_I32, TEMP_TB));
}

TCGv_i32 tcg_temp_ebb_new_i32(void)
{
    return temp_tcgv_i32(tcg_temp_new_internal(TCG_TYPE_I32, TEMP_EBB));
}

TCGv_i64 tcg_temp_new_i64(void)
{
    return temp_tcgv_i64(tcg_temp_new_internal(TCG_TYPE_I64, TEMP_TB));
}

TCGv_i64 tcg_temp_ebb_new_i64(void)
{
    return temp_tcgv_i64(tcg_temp_new_internal(TCG_TYPE_I64, TEMP_EBB));
}

TCGv_ptr tcg_temp_new_ptr(void)
{
    return temp_tcgv_ptr(tcg_temp_new_internal(TCG_TYPE_PTR, TEMP_TB));
}

TCGv_ptr tcg_temp_ebb_new_ptr(void)
{
    return temp_tcgv_ptr(tcg_temp_new_internal(TCG_TYPE_PTR, TEMP_EBB));
}

TCGv_i128 tcg_temp_new_i128(void)
{
    return temp_tcgv_i128(tcg_temp_new_internal(TCG_TYPE_I128, TEMP_TB));
}

TCGv_i128 tcg_temp_ebb_new_i128(void)
{
    return temp_tcgv_i128(tcg_temp_new_internal(TCG_TYPE_I128, TEMP_EBB));
}

TCGv_vec tcg_temp_new_vec(TCGType type)
{
    TCGTemp *t;

#ifdef CONFIG_DEBUG_TCG
    switch (type) {
    case TCG_TYPE_V64:
        assert(TCG_TARGET_HAS_v64);
        break;
    case TCG_TYPE_V128:
        assert(TCG_TARGET_HAS_v128);
        break;
    case TCG_TYPE_V256:
        assert(TCG_TARGET_HAS_v256);
        break;
    default:
        g_assert_not_reached();
    }
#endif

    t = tcg_temp_new_internal(type, TEMP_EBB);
    return temp_tcgv_vec(t);
}

/* Create a new temp of the same type as an existing temp.  */
TCGv_vec tcg_temp_new_vec_matching(TCGv_vec match)
{
    TCGTemp *t = tcgv_vec_temp(match);

    tcg_debug_assert(t->temp_allocated != 0);

    t = tcg_temp_new_internal(t->base_type, TEMP_EBB);
    return temp_tcgv_vec(t);
}

void tcg_temp_free_internal(TCGTemp *ts)
{
    TCGContext *s = tcg_ctx;

    if (ts == NULL) {
        return;
    }

    switch (ts->kind) {
    case TEMP_CONST:
    case TEMP_TB:
        /* Silently ignore free. */
        break;
    case TEMP_EBB:
        tcg_debug_assert(ts->temp_allocated != 0);
        ts->temp_allocated = 0;
        set_bit(temp_idx(ts), s->free_temps[ts->base_type].l);
        break;
    default:
        /* It never made sense to free TEMP_FIXED or TEMP_GLOBAL. */
        g_assert_not_reached();
    }
}

void tcg_temp_free_i32(TCGv_i32 arg)
{
    tcg_temp_free_internal(tcgv_i32_temp(arg));
}

void tcg_temp_free_i64(TCGv_i64 arg)
{
    tcg_temp_free_internal(tcgv_i64_temp(arg));
}

void tcg_temp_free_i128(TCGv_i128 arg)
{
    tcg_temp_free_internal(tcgv_i128_temp(arg));
}

void tcg_temp_free_ptr(TCGv_ptr arg)
{
    tcg_temp_free_internal(tcgv_ptr_temp(arg));
}

void tcg_temp_free_vec(TCGv_vec arg)
{
    tcg_temp_free_internal(tcgv_vec_temp(arg));
}

TCGTemp *tcg_constant_internal(TCGType type, int64_t val)
{
    TCGContext *s = tcg_ctx;
    GHashTable *h = s->const_table[type];
    TCGTemp *ts;

    if (h == NULL) {
        h = g_hash_table_new(g_int64_hash, g_int64_equal);
        s->const_table[type] = h;
    }

    if (type == TCG_TYPE_I32) {
        val = (int32_t)val;
    }

    ts = g_hash_table_lookup(h, &val);
    if (ts == NULL) {
        ts = tcg_temp_alloc(s);
        ts->base_type = type;
        ts->type = type;
        ts->kind = TEMP_CONST;
        ts->temp_allocated = 1;
        ts->val = val;
        g_hash_table_insert(h, &ts->val, ts);
    }

    return ts;
}

TCGv_i32 tcg_constant_i32(int32_t val)
{
    return temp_tcgv_i32(tcg_constant_internal(TCG_TYPE_I32, val));
}

TCGv_i64 tcg_constant_i64(int64_t val)
{
    return temp_tcgv_i64(tcg_constant_internal(TCG_TYPE_I64, val));
}

TCGv_vaddr tcg_constant_vaddr(uintptr_t val)
{
    return temp_tcgv_vaddr(tcg_constant_internal(TCG_TYPE_PTR, val));
}

TCGv_ptr tcg_constant_ptr_int(intptr_t val)
{
    return temp_tcgv_ptr(tcg_constant_internal(TCG_TYPE_PTR, val));
}

TCGv_vec tcg_constant_vec(TCGType type, unsigned vece, int64_t val)
{
    val = dup_const(vece, val);
    return temp_tcgv_vec(tcg_constant_internal(type, val));
}

TCGv_vec tcg_constant_vec_matching(TCGv_vec match, unsigned vece, int64_t val)
{
    TCGTemp *t = tcgv_vec_temp(match);

    tcg_debug_assert(t->temp_allocated != 0);
    return tcg_constant_vec(t->base_type, vece, val);
}

#ifdef CONFIG_DEBUG_TCG
size_t temp_idx(TCGTemp *ts)
{
    ptrdiff_t n = ts - tcg_ctx->temps;
    assert(n >= 0 && n < tcg_ctx->nb_temps);
    return n;
}

TCGTemp *tcgv_i32_temp(TCGv_i32 v)
{
    uintptr_t o = (uintptr_t)v - offsetof(TCGContext, temps);

    assert(o < sizeof(TCGTemp) * tcg_ctx->nb_temps);
    assert(o % sizeof(TCGTemp) == 0);

    return (void *)tcg_ctx + (uintptr_t)v;
}
#endif /* CONFIG_DEBUG_TCG */

/*
 * Return true if OP may appear in the opcode stream with TYPE.
 * Test the runtime variable that controls each opcode.
 */
bool tcg_op_supported(TCGOpcode op, TCGType type, unsigned flags)
{
    bool has_type;

    switch (type) {
    case TCG_TYPE_I32:
    case TCG_TYPE_I64:
        has_type = true;
        break;
    case TCG_TYPE_V64:
        has_type = TCG_TARGET_HAS_v64;
        break;
    case TCG_TYPE_V128:
        has_type = TCG_TARGET_HAS_v128;
        break;
    case TCG_TYPE_V256:
        has_type = TCG_TARGET_HAS_v256;
        break;
    default:
        has_type = false;
        break;
    }

    switch (op) {
    case INDEX_op_discard:
    case INDEX_op_set_label:
    case INDEX_op_call:
    case INDEX_op_br:
    case INDEX_op_mb:
    case INDEX_op_insn_start:
    case INDEX_op_exit_tb:
    case INDEX_op_goto_tb:
    case INDEX_op_goto_ptr:
        return true;

    case INDEX_op_qemu_ld:
        /* See fuse_pair_ld. */
        if (type == TCG_TYPE_V128 && (flags & TCGOP_QEMU_LD_TO_VEC)) {
            return has_type;
        }
        /* fall through */
    case INDEX_op_qemu_st:
        tcg_debug_assert(type <= TCG_TYPE_REG);
        return true;

    case INDEX_op_qemu_cmpxchg:
        return TCG_TARGET_HAS_qemu_cmpxchg;
    case INDEX_op_qemu_xadd:
        return TCG_TARGET_HAS_qemu_xadd;
    case INDEX_op_madd:
#ifdef TCG_TARGET_HAS_madd
        return true;
#else
        return false;
#endif
    case INDEX_op_sub_c:
    case INDEX_op_sub_cv:
#ifdef TCG_TARGET_HAS_sub_flags
        return true;
#else
        return false;
#endif
    case INDEX_op_alu_sh:
#ifdef TCG_TARGET_HAS_alu_sh
        return true;
#else
        return false;
#endif

    case INDEX_op_qemu_ld2:
    case INDEX_op_qemu_st2:
        tcg_debug_assert(type == TCG_TYPE_I128);
        goto do_lookup;

    case INDEX_op_add:
    case INDEX_op_and:
    case INDEX_op_brcond:
    case INDEX_op_deposit:
    case INDEX_op_extract:
    case INDEX_op_ld8u:
    case INDEX_op_ld8s:
    case INDEX_op_ld16u:
    case INDEX_op_ld16s:
    case INDEX_op_ld:
    case INDEX_op_mov:
    case INDEX_op_movcond:
    case INDEX_op_negsetcond:
    case INDEX_op_or:
    case INDEX_op_setcond:
    case INDEX_op_sextract:
    case INDEX_op_st8:
    case INDEX_op_st16:
    case INDEX_op_st:
    case INDEX_op_xor:
        return has_type;

    case INDEX_op_ld32u:
    case INDEX_op_ld32s:
    case INDEX_op_st32:
    case INDEX_op_ext_i32_i64:
    case INDEX_op_extu_i32_i64:
    case INDEX_op_extrl_i64_i32:
    case INDEX_op_extrh_i64_i32:
        return true;

    case INDEX_op_mov_vec:
    case INDEX_op_dup_vec:
    case INDEX_op_dupm_vec:
    case INDEX_op_ld_vec:
    case INDEX_op_st_vec:
    case INDEX_op_add_vec:
    case INDEX_op_sub_vec:
    case INDEX_op_and_vec:
    case INDEX_op_or_vec:
    case INDEX_op_xor_vec:
    case INDEX_op_cmp_vec:
        return has_type;
    case INDEX_op_not_vec:
        return has_type && TCG_TARGET_HAS_not_vec;
    case INDEX_op_neg_vec:
        return has_type && TCG_TARGET_HAS_neg_vec;
    case INDEX_op_abs_vec:
        return has_type && TCG_TARGET_HAS_abs_vec;
    case INDEX_op_andc_vec:
        return has_type && TCG_TARGET_HAS_andc_vec;
    case INDEX_op_orc_vec:
        return has_type && TCG_TARGET_HAS_orc_vec;
    case INDEX_op_nand_vec:
        return has_type && TCG_TARGET_HAS_nand_vec;
    case INDEX_op_nor_vec:
        return has_type && TCG_TARGET_HAS_nor_vec;
    case INDEX_op_eqv_vec:
        return has_type && TCG_TARGET_HAS_eqv_vec;
    case INDEX_op_mul_vec:
        return has_type && TCG_TARGET_HAS_mul_vec;
    case INDEX_op_shli_vec:
    case INDEX_op_shri_vec:
    case INDEX_op_sari_vec:
        return has_type && TCG_TARGET_HAS_shi_vec;
    case INDEX_op_shls_vec:
    case INDEX_op_shrs_vec:
    case INDEX_op_sars_vec:
        return has_type && TCG_TARGET_HAS_shs_vec;
    case INDEX_op_shlv_vec:
    case INDEX_op_shrv_vec:
    case INDEX_op_sarv_vec:
        return has_type && TCG_TARGET_HAS_shv_vec;
    case INDEX_op_rotli_vec:
        return has_type && TCG_TARGET_HAS_roti_vec;
    case INDEX_op_rotls_vec:
        return has_type && TCG_TARGET_HAS_rots_vec;
    case INDEX_op_rotlv_vec:
    case INDEX_op_rotrv_vec:
        return has_type && TCG_TARGET_HAS_rotv_vec;
    case INDEX_op_ssadd_vec:
    case INDEX_op_usadd_vec:
    case INDEX_op_sssub_vec:
    case INDEX_op_ussub_vec:
        return has_type && TCG_TARGET_HAS_sat_vec;
    case INDEX_op_smin_vec:
    case INDEX_op_umin_vec:
    case INDEX_op_smax_vec:
    case INDEX_op_umax_vec:
        return has_type && TCG_TARGET_HAS_minmax_vec;
    case INDEX_op_pair_vec:
        return type == TCG_TYPE_V128 && has_type && TCG_TARGET_HAS_pair_vec;
    case INDEX_op_shufb_vec:
        return type == TCG_TYPE_V128 && has_type && TCG_TARGET_HAS_shufb_vec;
    case INDEX_op_mulu32_vec:
        return type == TCG_TYPE_V128 && has_type && TCG_TARGET_HAS_mulu32_vec;
    case INDEX_op_merge64_vec:
        return type == TCG_TYPE_V128 && has_type && TCG_TARGET_HAS_merge64_vec;
    case INDEX_op_bitsel_vec:
        return has_type && TCG_TARGET_HAS_bitsel_vec;
    case INDEX_op_cmpsel_vec:
        return has_type && TCG_TARGET_HAS_cmpsel_vec;

    default:
        if (op < INDEX_op_last_generic) {
            const TCGOutOp *outop;
            TCGConstraintSetIndex con_set;

            if (!has_type) {
                return false;
            }

    do_lookup:
            outop = all_outop[op];
            tcg_debug_assert(outop != NULL);

            con_set = outop->static_constraint;
            if (con_set == C_Dynamic) {
                con_set = outop->dynamic_constraint(type, flags);
            }
            if (con_set >= 0) {
                return true;
            }
            tcg_debug_assert(con_set == C_NotImplemented);
            return false;
        }
        tcg_debug_assert(op < NB_OPS);
        return true;

    case INDEX_op_last_generic:
        g_assert_not_reached();
    }
}

bool tcg_op_deposit_valid(TCGType type, unsigned ofs, unsigned len)
{
    unsigned width;

    tcg_debug_assert(type == TCG_TYPE_I32 || type == TCG_TYPE_I64);
    width = (type == TCG_TYPE_I32 ? 32 : 64);

    tcg_debug_assert(ofs < width);
    tcg_debug_assert(len > 0);
    tcg_debug_assert(len <= width - ofs);

    return TCG_TARGET_deposit_valid(type, ofs, len);
}

static TCGOp *tcg_op_alloc(TCGOpcode opc, unsigned nargs);

static void tcg_gen_callN(void *func, TCGHelperInfo *info,
                          TCGTemp *ret, TCGTemp **args)
{
    TCGv_i64 extend_free[MAX_CALL_IARGS];
    int n_extend = 0;
    TCGOp *op;
    int i, n, pi = 0, total_args;

    if (unlikely(g_once_init_enter(HELPER_INFO_INIT(info)))) {
        init_call_layout(info);
        g_once_init_leave(HELPER_INFO_INIT(info), HELPER_INFO_INIT_VAL(info));
    }

    total_args = info->nr_out + info->nr_in + 2;
    op = tcg_op_alloc(INDEX_op_call, total_args);

#ifdef CONFIG_PLUGIN
    /* Flag helpers that may affect guest state */
    if (tcg_ctx->plugin_insn && !(info->flags & TCG_CALL_NO_SIDE_EFFECTS)) {
        tcg_ctx->plugin_insn->calls_helpers = true;
    }
#endif

    TCGOP_CALLO(op) = n = info->nr_out;
    switch (n) {
    case 0:
        tcg_debug_assert(ret == NULL);
        break;
    case 1:
        tcg_debug_assert(ret != NULL);
        op->args[pi++] = temp_arg(ret);
        break;
    case 2:
    case 4:
        tcg_debug_assert(ret != NULL);
        tcg_debug_assert(ret->base_type == ret->type + ctz32(n));
        tcg_debug_assert(ret->temp_subindex == 0);
        for (i = 0; i < n; ++i) {
            op->args[pi++] = temp_arg(ret + i);
        }
        break;
    default:
        g_assert_not_reached();
    }

    TCGOP_CALLI(op) = n = info->nr_in;
    for (i = 0; i < n; i++) {
        const TCGCallArgumentLoc *loc = &info->in[i];
        TCGTemp *ts = args[loc->arg_idx] + loc->tmp_subindex;

        switch (loc->kind) {
        case TCG_CALL_ARG_NORMAL:
        case TCG_CALL_ARG_BY_REF:
        case TCG_CALL_ARG_BY_REF_N:
            op->args[pi++] = temp_arg(ts);
            break;

        case TCG_CALL_ARG_EXTEND_U:
        case TCG_CALL_ARG_EXTEND_S:
            {
                TCGv_i64 temp = tcg_temp_ebb_new_i64();
                TCGv_i32 orig = temp_tcgv_i32(ts);

                if (loc->kind == TCG_CALL_ARG_EXTEND_S) {
                    tcg_gen_ext_i32_i64(temp, orig);
                } else {
                    tcg_gen_extu_i32_i64(temp, orig);
                }
                op->args[pi++] = tcgv_i64_arg(temp);
                extend_free[n_extend++] = temp;
            }
            break;

        default:
            g_assert_not_reached();
        }
    }
    op->args[pi++] = (uintptr_t)func;
    op->args[pi++] = (uintptr_t)info;
    tcg_debug_assert(pi == total_args);

    if (tcg_ctx->emit_before_op) {
        QTAILQ_INSERT_BEFORE(tcg_ctx->emit_before_op, op, link);
    } else {
        QTAILQ_INSERT_TAIL(&tcg_ctx->ops, op, link);
    }

    tcg_debug_assert(n_extend < ARRAY_SIZE(extend_free));
    for (i = 0; i < n_extend; ++i) {
        tcg_temp_free_i64(extend_free[i]);
    }
}

void tcg_gen_call0(void *func, TCGHelperInfo *info, TCGTemp *ret)
{
    tcg_gen_callN(func, info, ret, NULL);
}

void tcg_gen_call1(void *func, TCGHelperInfo *info, TCGTemp *ret, TCGTemp *t1)
{
    tcg_gen_callN(func, info, ret, &t1);
}

void tcg_gen_call2(void *func, TCGHelperInfo *info, TCGTemp *ret,
                   TCGTemp *t1, TCGTemp *t2)
{
    TCGTemp *args[2] = { t1, t2 };
    tcg_gen_callN(func, info, ret, args);
}

void tcg_gen_call3(void *func, TCGHelperInfo *info, TCGTemp *ret,
                   TCGTemp *t1, TCGTemp *t2, TCGTemp *t3)
{
    TCGTemp *args[3] = { t1, t2, t3 };
    tcg_gen_callN(func, info, ret, args);
}

void tcg_gen_call4(void *func, TCGHelperInfo *info, TCGTemp *ret,
                   TCGTemp *t1, TCGTemp *t2, TCGTemp *t3, TCGTemp *t4)
{
    TCGTemp *args[4] = { t1, t2, t3, t4 };
    tcg_gen_callN(func, info, ret, args);
}

void tcg_gen_call5(void *func, TCGHelperInfo *info, TCGTemp *ret, TCGTemp *t1,
                   TCGTemp *t2, TCGTemp *t3, TCGTemp *t4, TCGTemp *t5)
{
    TCGTemp *args[5] = { t1, t2, t3, t4, t5 };
    tcg_gen_callN(func, info, ret, args);
}

void tcg_gen_call6(void *func, TCGHelperInfo *info, TCGTemp *ret,
                   TCGTemp *t1, TCGTemp *t2, TCGTemp *t3,
                   TCGTemp *t4, TCGTemp *t5, TCGTemp *t6)
{
    TCGTemp *args[6] = { t1, t2, t3, t4, t5, t6 };
    tcg_gen_callN(func, info, ret, args);
}

void tcg_gen_call7(void *func, TCGHelperInfo *info, TCGTemp *ret, TCGTemp *t1,
                   TCGTemp *t2, TCGTemp *t3, TCGTemp *t4,
                   TCGTemp *t5, TCGTemp *t6, TCGTemp *t7)
{
    TCGTemp *args[7] = { t1, t2, t3, t4, t5, t6, t7 };
    tcg_gen_callN(func, info, ret, args);
}

static void tcg_reg_alloc_start(TCGContext *s)
{
    int i, n;

    for (i = 0, n = s->nb_temps; i < n; i++) {
        TCGTemp *ts = &s->temps[i];
        TCGTempVal val = TEMP_VAL_MEM;

        switch (ts->kind) {
        case TEMP_CONST:
            val = TEMP_VAL_CONST;
            break;
        case TEMP_FIXED:
            val = TEMP_VAL_REG;
            break;
        case TEMP_GLOBAL:
            break;
        case TEMP_EBB:
            val = TEMP_VAL_DEAD;
            /* fall through */
        case TEMP_TB:
            ts->mem_allocated = 0;
            break;
        default:
            g_assert_not_reached();
        }
        ts->val_type = val;
    }

    memset(s->reg_to_temp, 0, sizeof(s->reg_to_temp));
}

static char *tcg_get_arg_str_ptr(TCGContext *s, char *buf, int buf_size,
                                 TCGTemp *ts)
{
    int idx = temp_idx(ts);

    switch (ts->kind) {
    case TEMP_FIXED:
    case TEMP_GLOBAL:
        pstrcpy(buf, buf_size, ts->name);
        break;
    case TEMP_TB:
        snprintf(buf, buf_size, "loc%d", idx - s->nb_globals);
        break;
    case TEMP_EBB:
        snprintf(buf, buf_size, "tmp%d", idx - s->nb_globals);
        break;
    case TEMP_CONST:
        switch (ts->type) {
        case TCG_TYPE_I32:
            snprintf(buf, buf_size, "$0x%x", (int32_t)ts->val);
            break;
        case TCG_TYPE_I64:
            snprintf(buf, buf_size, "$0x%" PRIx64, ts->val);
            break;
        case TCG_TYPE_V64:
        case TCG_TYPE_V128:
        case TCG_TYPE_V256:
            snprintf(buf, buf_size, "v%d$0x%" PRIx64,
                     64 << (ts->type - TCG_TYPE_V64), ts->val);
            break;
        default:
            g_assert_not_reached();
        }
        break;
    }
    return buf;
}

static char *tcg_get_arg_str(TCGContext *s, char *buf,
                             int buf_size, TCGArg arg)
{
    return tcg_get_arg_str_ptr(s, buf, buf_size, arg_temp(arg));
}

static const char * const cond_name[] =
{
    [TCG_COND_NEVER] = "never",
    [TCG_COND_ALWAYS] = "always",
    [TCG_COND_EQ] = "eq",
    [TCG_COND_NE] = "ne",
    [TCG_COND_LT] = "lt",
    [TCG_COND_GE] = "ge",
    [TCG_COND_LE] = "le",
    [TCG_COND_GT] = "gt",
    [TCG_COND_LTU] = "ltu",
    [TCG_COND_GEU] = "geu",
    [TCG_COND_LEU] = "leu",
    [TCG_COND_GTU] = "gtu",
    [TCG_COND_TSTEQ] = "tsteq",
    [TCG_COND_TSTNE] = "tstne",
};

static const char * const ldst_name[(MO_BSWAP | MO_SSIZE) + 1] =
{
    [MO_UB]   = "ub",
    [MO_SB]   = "sb",
    [MO_LEUW] = "leuw",
    [MO_LESW] = "lesw",
    [MO_LEUL] = "leul",
    [MO_LESL] = "lesl",
    [MO_LEUQ] = "leq",
    [MO_BEUW] = "beuw",
    [MO_BESW] = "besw",
    [MO_BEUL] = "beul",
    [MO_BESL] = "besl",
    [MO_BEUQ] = "beq",
    [MO_128 + MO_BE] = "beo",
    [MO_128 + MO_LE] = "leo",
};

static const char * const alignment_name[(MO_AMASK >> MO_ASHIFT) + 1] = {
    [MO_UNALN >> MO_ASHIFT]    = "un+",
    [MO_ALIGN >> MO_ASHIFT]    = "al+",
    [MO_ALIGN_2 >> MO_ASHIFT]  = "al2+",
    [MO_ALIGN_4 >> MO_ASHIFT]  = "al4+",
    [MO_ALIGN_8 >> MO_ASHIFT]  = "al8+",
    [MO_ALIGN_16 >> MO_ASHIFT] = "al16+",
    [MO_ALIGN_32 >> MO_ASHIFT] = "al32+",
    [MO_ALIGN_64 >> MO_ASHIFT] = "al64+",
};

static const char * const atom_name[(MO_ATOM_MASK >> MO_ATOM_SHIFT) + 1] = {
    [MO_ATOM_IFALIGN >> MO_ATOM_SHIFT] = "",
    [MO_ATOM_IFALIGN_PAIR >> MO_ATOM_SHIFT] = "pair+",
    [MO_ATOM_WITHIN16 >> MO_ATOM_SHIFT] = "w16+",
    [MO_ATOM_WITHIN16_PAIR >> MO_ATOM_SHIFT] = "w16p+",
    [MO_ATOM_SUBALIGN >> MO_ATOM_SHIFT] = "sub+",
    [MO_ATOM_NONE >> MO_ATOM_SHIFT] = "noat+",
};

static const char bswap_flag_name[][6] = {
    [TCG_BSWAP_IZ] = "iz",
    [TCG_BSWAP_OZ] = "oz",
    [TCG_BSWAP_OS] = "os",
    [TCG_BSWAP_IZ | TCG_BSWAP_OZ] = "iz,oz",
    [TCG_BSWAP_IZ | TCG_BSWAP_OS] = "iz,os",
};

#ifdef CONFIG_PLUGIN
static const char * const plugin_from_name[] = {
    "from-tb",
    "from-insn",
    "after-insn",
    "after-tb",
};
#endif

static inline bool tcg_regset_single(TCGRegSet d)
{
    return (d & (d - 1)) == 0;
}

static inline TCGReg tcg_regset_first(TCGRegSet d)
{
    if (TCG_TARGET_NB_REGS <= 32) {
        return ctz32(d);
    } else {
        return ctz64(d);
    }
}

/* Return only the number of characters output -- no error return. */
#define ne_fprintf(...) \
    ({ int ret_ = fprintf(__VA_ARGS__); ret_ >= 0 ? ret_ : 0; })

void tcg_dump_ops(TCGContext *s, FILE *f, bool have_prefs)
{
    char buf[128];
    TCGOp *op;

    QTAILQ_FOREACH(op, &s->ops, link) {
        int i, k, nb_oargs, nb_iargs, nb_cargs;
        const TCGOpDef *def;
        TCGOpcode c;
        int col = 0;

        c = op->opc;
        def = &tcg_op_defs[c];

        if (c == INDEX_op_insn_start) {
            nb_oargs = 0;
            col += ne_fprintf(f, "\n ----");

            for (i = 0, k = INSN_START_WORDS; i < k; ++i) {
                col += ne_fprintf(f, " %016" PRIx64,
                                  tcg_get_insn_start_param(op, i));
            }
        } else if (c == INDEX_op_call) {
            const TCGHelperInfo *info = tcg_call_info(op);
            void *func = tcg_call_func(op);

            /* variable number of arguments */
            nb_oargs = TCGOP_CALLO(op);
            nb_iargs = TCGOP_CALLI(op);
            nb_cargs = def->nb_cargs;

            col += ne_fprintf(f, " %s ", def->name);

            /*
             * Print the function name from TCGHelperInfo, if available.
             * Note that plugins have a template function for the info,
             * but the actual function pointer comes from the plugin.
             */
            if (func == info->func) {
                col += ne_fprintf(f, "%s", info->name);
            } else {
                col += ne_fprintf(f, "plugin(%p)", func);
            }

            col += ne_fprintf(f, ",$0x%x,$%d", info->flags, nb_oargs);
            for (i = 0; i < nb_oargs; i++) {
                col += ne_fprintf(f, ",%s", tcg_get_arg_str(s, buf, sizeof(buf),
                                                            op->args[i]));
            }
            for (i = 0; i < nb_iargs; i++) {
                TCGArg arg = op->args[nb_oargs + i];
                const char *t = tcg_get_arg_str(s, buf, sizeof(buf), arg);
                col += ne_fprintf(f, ",%s", t);
            }
        } else {
            if (def->flags & TCG_OPF_INT) {
                col += ne_fprintf(f, " %s_i%d ",
                                  def->name,
                                  tcg_type_bits(TCGOP_TYPE(op)));
            } else if (def->flags & TCG_OPF_VECTOR) {
                col += ne_fprintf(f, "%s v%d,e%d,",
                                  def->name,
                                  tcg_type_bits(TCGOP_TYPE(op)),
                                  8 << TCGOP_VECE(op));
            } else {
                col += ne_fprintf(f, " %s ", def->name);
            }

            nb_oargs = def->nb_oargs;
            nb_iargs = def->nb_iargs;
            nb_cargs = def->nb_cargs;

            k = 0;
            for (i = 0; i < nb_oargs; i++) {
                const char *sep =  k ? "," : "";
                col += ne_fprintf(f, "%s%s", sep,
                                  tcg_get_arg_str(s, buf, sizeof(buf),
                                                  op->args[k++]));
            }
            for (i = 0; i < nb_iargs; i++) {
                const char *sep =  k ? "," : "";
                col += ne_fprintf(f, "%s%s", sep,
                                  tcg_get_arg_str(s, buf, sizeof(buf),
                                                  op->args[k++]));
            }
            switch (c) {
            case INDEX_op_brcond:
            case INDEX_op_setcond:
            case INDEX_op_negsetcond:
            case INDEX_op_movcond:
            case INDEX_op_cmp_vec:
            case INDEX_op_cmpsel_vec:
                if (op->args[k] < ARRAY_SIZE(cond_name)
                    && cond_name[op->args[k]]) {
                    col += ne_fprintf(f, ",%s", cond_name[op->args[k++]]);
                } else {
                    col += ne_fprintf(f, ",$0x%" TCG_PRIlx, op->args[k++]);
                }
                i = 1;
                break;
            case INDEX_op_qemu_ld:
            case INDEX_op_qemu_st:
            case INDEX_op_qemu_ld2:
            case INDEX_op_qemu_st2:
            case INDEX_op_qemu_cmpxchg:
            case INDEX_op_qemu_xadd:
                {
                    const char *s_al, *s_tlb, *s_op, *s_at;
                    int32_t ofs = (uint64_t)op->args[k] >> 32;
                    MemOpIdx oi = op->args[k++];
                    MemOp mop = get_memop(oi);
                    unsigned ix = get_mmuidx(oi);

                    if (ofs) {
                        col += ne_fprintf(f, ",%+d", ofs);
                    }

                    s_tlb = mop & MO_ALIGN_TLB_ONLY ? "tlb+" : "";
                    s_al = alignment_name[(mop & MO_AMASK) >> MO_ASHIFT];
                    s_op = ldst_name[mop & (MO_BSWAP | MO_SSIZE)];
                    s_at = atom_name[(mop & MO_ATOM_MASK) >> MO_ATOM_SHIFT];
                    mop &= ~(MO_AMASK | MO_BSWAP | MO_SSIZE |
                             MO_ATOM_MASK | MO_ALIGN_TLB_ONLY);

                    /* If all fields are accounted for, print symbolically. */
                    if (!mop && s_al && s_op && s_at) {
                        col += ne_fprintf(f, ",%s%s%s%s,%u",
                                          s_at, s_al, s_tlb, s_op, ix);
                    } else {
                        mop = get_memop(oi);
                        col += ne_fprintf(f, ",$0x%x,%u", mop, ix);
                    }
                    i = 1;
                }
                break;
            case INDEX_op_bswap16:
            case INDEX_op_bswap32:
            case INDEX_op_bswap64:
            case INDEX_op_revbit32:
                {
                    TCGArg flags = op->args[k];
                    const char *name = NULL;

                    if (flags < ARRAY_SIZE(bswap_flag_name)) {
                        name = bswap_flag_name[flags];
                    }
                    if (name && name[0]) {
                        col += ne_fprintf(f, ",%s", name);
                    } else {
                        col += ne_fprintf(f, ",$0x%" TCG_PRIlx, flags);
                    }
                    i = k = 1;
                }
                break;
#ifdef CONFIG_PLUGIN
            case INDEX_op_plugin_cb:
                {
                    TCGArg from = op->args[k++];
                    const char *name = NULL;

                    if (from < ARRAY_SIZE(plugin_from_name)) {
                        name = plugin_from_name[from];
                    }
                    if (name) {
                        col += ne_fprintf(f, "%s", name);
                    } else {
                        col += ne_fprintf(f, "$0x%" TCG_PRIlx, from);
                    }
                    i = 1;
                }
                break;
#endif
            default:
                i = 0;
                break;
            }
            switch (c) {
            case INDEX_op_set_label:
            case INDEX_op_br:
            case INDEX_op_brcond:
                col += ne_fprintf(f, "%s$L%d", k ? "," : "",
                                  arg_label(op->args[k])->id);
                i++, k++;
                break;
            case INDEX_op_mb:
                {
                    TCGBar membar = op->args[k];
                    const char *b_op, *m_op;

                    switch (membar & TCG_BAR_SC) {
                    case 0:
                        b_op = "none";
                        break;
                    case TCG_BAR_LDAQ:
                        b_op = "acq";
                        break;
                    case TCG_BAR_STRL:
                        b_op = "rel";
                        break;
                    case TCG_BAR_SC:
                        b_op = "seq";
                        break;
                    default:
                        g_assert_not_reached();
                    }

                    switch (membar & TCG_MO_ALL) {
                    case 0:
                        m_op = "none";
                        break;
                    case TCG_MO_LD_LD:
                        m_op = "rr";
                        break;
                    case TCG_MO_LD_ST:
                        m_op = "rw";
                        break;
                    case TCG_MO_ST_LD:
                        m_op = "wr";
                        break;
                    case TCG_MO_ST_ST:
                        m_op = "ww";
                        break;
                    case TCG_MO_LD_LD | TCG_MO_LD_ST:
                        m_op = "rr+rw";
                        break;
                    case TCG_MO_LD_LD | TCG_MO_ST_LD:
                        m_op = "rr+wr";
                        break;
                    case TCG_MO_LD_LD | TCG_MO_ST_ST:
                        m_op = "rr+ww";
                        break;
                    case TCG_MO_LD_ST | TCG_MO_ST_LD:
                        m_op = "rw+wr";
                        break;
                    case TCG_MO_LD_ST | TCG_MO_ST_ST:
                        m_op = "rw+ww";
                        break;
                    case TCG_MO_ST_LD | TCG_MO_ST_ST:
                        m_op = "wr+ww";
                        break;
                    case TCG_MO_LD_LD | TCG_MO_LD_ST | TCG_MO_ST_LD:
                        m_op = "rr+rw+wr";
                        break;
                    case TCG_MO_LD_LD | TCG_MO_LD_ST | TCG_MO_ST_ST:
                        m_op = "rr+rw+ww";
                        break;
                    case TCG_MO_LD_LD | TCG_MO_ST_LD | TCG_MO_ST_ST:
                        m_op = "rr+wr+ww";
                        break;
                    case TCG_MO_LD_ST | TCG_MO_ST_LD | TCG_MO_ST_ST:
                        m_op = "rw+wr+ww";
                        break;
                    case TCG_MO_ALL:
                        m_op = "all";
                        break;
                    default:
                        g_assert_not_reached();
                    }

                    col += ne_fprintf(f, "%s%s:%s", (k ? "," : ""), b_op, m_op);
                    i++, k++;
                }
                break;
            default:
                break;
            }
            for (; i < nb_cargs; i++, k++) {
                col += ne_fprintf(f, "%s$0x%" TCG_PRIlx, k ? "," : "",
                                  op->args[k]);
            }
        }

        if (have_prefs || op->life) {
            for (; col < 40; ++col) {
                putc(' ', f);
            }
        }

        if (op->life) {
            unsigned life = op->life;

            if (life & (SYNC_ARG * 3)) {
                ne_fprintf(f, "  sync:");
                for (i = 0; i < 2; ++i) {
                    if (life & (SYNC_ARG << i)) {
                        ne_fprintf(f, " %d", i);
                    }
                }
            }
            life /= DEAD_ARG;
            if (life) {
                ne_fprintf(f, "  dead:");
                for (i = 0; life; ++i, life >>= 1) {
                    if (life & 1) {
                        ne_fprintf(f, " %d", i);
                    }
                }
            }
        }

        if (have_prefs) {
            for (i = 0; i < nb_oargs; ++i) {
                TCGRegSet set = output_pref(op, i);

                if (i == 0) {
                    ne_fprintf(f, "  pref=");
                } else {
                    ne_fprintf(f, ",");
                }
                if (set == 0) {
                    ne_fprintf(f, "none");
                } else if (set == MAKE_64BIT_MASK(0, TCG_TARGET_NB_REGS)) {
                    ne_fprintf(f, "all");
#ifdef CONFIG_DEBUG_TCG
                } else if (tcg_regset_single(set)) {
                    TCGReg reg = tcg_regset_first(set);
                    ne_fprintf(f, "%s", tcg_target_reg_names[reg]);
#endif
                } else if (TCG_TARGET_NB_REGS <= 32) {
                    ne_fprintf(f, "0x%x", (uint32_t)set);
                } else {
                    ne_fprintf(f, "0x%" PRIx64, (uint64_t)set);
                }
            }
        }

        putc('\n', f);
    }
}

/* we give more priority to constraints with less registers */
static int get_constraint_priority(const TCGArgConstraint *arg_ct, int k)
{
    int n;

    arg_ct += k;
    n = ctpop64(arg_ct->regs);

    /*
     * Sort constraints of a single register first, which includes output
     * aliases (which must exactly match the input already allocated).
     */
    if (n == 1 || arg_ct->oalias) {
        return INT_MAX;
    }

    /*
     * Sort register pairs next, first then second immediately after.
     * Arbitrarily sort multiple pairs by the index of the first reg;
     * there shouldn't be many pairs.
     */
    switch (arg_ct->pair) {
    case 1:
    case 3:
        return (k + 1) * 2;
    case 2:
        return (arg_ct->pair_index + 1) * 2 - 1;
    }

    /* Finally, sort by decreasing register count. */
    assert(n > 1);
    return -n;
}

/* sort from highest priority to lowest */
static void sort_constraints(TCGArgConstraint *a, int start, int n)
{
    int i, j;

    for (i = 0; i < n; i++) {
        a[start + i].sort_index = start + i;
    }
    if (n <= 1) {
        return;
    }
    for (i = 0; i < n - 1; i++) {
        for (j = i + 1; j < n; j++) {
            int p1 = get_constraint_priority(a, a[start + i].sort_index);
            int p2 = get_constraint_priority(a, a[start + j].sort_index);
            if (p1 < p2) {
                int tmp = a[start + i].sort_index;
                a[start + i].sort_index = a[start + j].sort_index;
                a[start + j].sort_index = tmp;
            }
        }
    }
}

static const TCGArgConstraint empty_cts[TCG_MAX_OP_ARGS];
static TCGArgConstraint all_cts[ARRAY_SIZE(constraint_sets)][TCG_MAX_OP_ARGS];

static void process_constraint_sets(void)
{
    for (size_t c = 0; c < ARRAY_SIZE(constraint_sets); ++c) {
        const TCGConstraintSet *tdefs = &constraint_sets[c];
        TCGArgConstraint *args_ct = all_cts[c];
        int nb_oargs = tdefs->nb_oargs;
        int nb_iargs = tdefs->nb_iargs;
        int nb_args = nb_oargs + nb_iargs;
        bool saw_alias_pair = false;

        for (int i = 0; i < nb_args; i++) {
            const char *ct_str = tdefs->args_ct_str[i];
            bool input_p = i >= nb_oargs;
            int o;

            switch (*ct_str) {
            case '0' ... '9':
                o = *ct_str - '0';
                tcg_debug_assert(input_p);
                tcg_debug_assert(o < nb_oargs);
                tcg_debug_assert(args_ct[o].regs != 0);
                tcg_debug_assert(!args_ct[o].oalias);
                args_ct[i] = args_ct[o];
                /* The output sets oalias.  */
                args_ct[o].oalias = 1;
                args_ct[o].alias_index = i;
                /* The input sets ialias. */
                args_ct[i].ialias = 1;
                args_ct[i].alias_index = o;
                if (args_ct[i].pair) {
                    saw_alias_pair = true;
                }
                tcg_debug_assert(ct_str[1] == '\0');
                continue;

            case '&':
                tcg_debug_assert(!input_p);
                args_ct[i].newreg = true;
                ct_str++;
                break;

            case 'p': /* plus */
                /* Allocate to the register after the previous. */
                tcg_debug_assert(i > (input_p ? nb_oargs : 0));
                o = i - 1;
                tcg_debug_assert(!args_ct[o].pair);
                tcg_debug_assert(!args_ct[o].ct);
                args_ct[i] = (TCGArgConstraint){
                    .pair = 2,
                    .pair_index = o,
                    .regs = args_ct[o].regs << 1,
                    .newreg = args_ct[o].newreg,
                };
                args_ct[o].pair = 1;
                args_ct[o].pair_index = i;
                tcg_debug_assert(ct_str[1] == '\0');
                continue;

            case 'm': /* minus */
                /* Allocate to the register before the previous. */
                tcg_debug_assert(i > (input_p ? nb_oargs : 0));
                o = i - 1;
                tcg_debug_assert(!args_ct[o].pair);
                tcg_debug_assert(!args_ct[o].ct);
                args_ct[i] = (TCGArgConstraint){
                    .pair = 1,
                    .pair_index = o,
                    .regs = args_ct[o].regs >> 1,
                    .newreg = args_ct[o].newreg,
                };
                args_ct[o].pair = 2;
                args_ct[o].pair_index = i;
                tcg_debug_assert(ct_str[1] == '\0');
                continue;
            }

            do {
                switch (*ct_str) {
                case 'i':
                    args_ct[i].ct |= TCG_CT_CONST;
                    break;
#ifdef TCG_REG_ZERO
                case 'z':
                    args_ct[i].ct |= TCG_CT_REG_ZERO;
                    break;
#endif

                /* Include all of the target-specific constraints. */

#undef CONST
#define CONST(CASE, MASK) \
    case CASE: args_ct[i].ct |= MASK; break;
#define REGS(CASE, MASK) \
    case CASE: args_ct[i].regs |= MASK; break;

#include "tcg-target-con-str.h"

#undef REGS
#undef CONST
                default:
                case '0' ... '9':
                case '&':
                case 'p':
                case 'm':
                    /* Typo in TCGConstraintSet constraint. */
                    g_assert_not_reached();
                }
            } while (*++ct_str != '\0');
        }

        /*
         * Fix up output pairs that are aliased with inputs.
         * When we created the alias, we copied pair from the output.
         * There are three cases:
         *    (1a) Pairs of inputs alias pairs of outputs.
         *    (1b) One input aliases the first of a pair of outputs.
         *    (2)  One input aliases the second of a pair of outputs.
         *
         * Case 1a is handled by making sure that the pair_index'es are
         * properly updated so that they appear the same as a pair of inputs.
         *
         * Case 1b is handled by setting the pair_index of the input to
         * itself, simply so it doesn't point to an unrelated argument.
         * Since we don't encounter the "second" during the input allocation
         * phase, nothing happens with the second half of the input pair.
         *
         * Case 2 is handled by setting the second input to pair=3, the
         * first output to pair=3, and the pair_index'es to match.
         */
        if (saw_alias_pair) {
            for (int i = nb_oargs; i < nb_args; i++) {
                int o, o2, i2;

                /*
                 * Since [0-9pm] must be alone in the constraint string,
                 * the only way they can both be set is if the pair comes
                 * from the output alias.
                 */
                if (!args_ct[i].ialias) {
                    continue;
                }
                switch (args_ct[i].pair) {
                case 0:
                    break;
                case 1:
                    o = args_ct[i].alias_index;
                    o2 = args_ct[o].pair_index;
                    tcg_debug_assert(args_ct[o].pair == 1);
                    tcg_debug_assert(args_ct[o2].pair == 2);
                    if (args_ct[o2].oalias) {
                        /* Case 1a */
                        i2 = args_ct[o2].alias_index;
                        tcg_debug_assert(args_ct[i2].pair == 2);
                        args_ct[i2].pair_index = i;
                        args_ct[i].pair_index = i2;
                    } else {
                        /* Case 1b */
                        args_ct[i].pair_index = i;
                    }
                    break;
                case 2:
                    o = args_ct[i].alias_index;
                    o2 = args_ct[o].pair_index;
                    tcg_debug_assert(args_ct[o].pair == 2);
                    tcg_debug_assert(args_ct[o2].pair == 1);
                    if (args_ct[o2].oalias) {
                        /* Case 1a */
                        i2 = args_ct[o2].alias_index;
                        tcg_debug_assert(args_ct[i2].pair == 1);
                        args_ct[i2].pair_index = i;
                        args_ct[i].pair_index = i2;
                    } else {
                        /* Case 2 */
                        args_ct[i].pair = 3;
                        args_ct[o2].pair = 3;
                        args_ct[i].pair_index = o2;
                        args_ct[o2].pair_index = i;
                    }
                    break;
                default:
                    g_assert_not_reached();
                }
            }
        }

        /* sort the constraints (XXX: this is just an heuristic) */
        sort_constraints(args_ct, 0, nb_oargs);
        sort_constraints(args_ct, nb_oargs, nb_iargs);
    }
}

static const TCGArgConstraint *op_args_ct(TCGOpcode opc, TCGType type,
                                          unsigned flags)
{
    const TCGOpDef *def = &tcg_op_defs[opc];
    const TCGOutOp *outop = all_outop[opc];
    TCGConstraintSetIndex con_set;

    if (def->flags & TCG_OPF_NOT_PRESENT) {
        return empty_cts;
    }

    if (outop) {
        con_set = outop->static_constraint;
        if (con_set == C_Dynamic) {
            con_set = outop->dynamic_constraint(type, flags);
        }
    } else {
        con_set = tcg_target_op_def(opc, type, flags);
    }
    tcg_debug_assert(con_set >= 0);
    tcg_debug_assert(con_set < ARRAY_SIZE(constraint_sets));

    /* The constraint arguments must match TCGOpcode arguments. */
    tcg_debug_assert(constraint_sets[con_set].nb_oargs == def->nb_oargs);
    tcg_debug_assert(constraint_sets[con_set].nb_iargs == def->nb_iargs);

    return all_cts[con_set];
}

static const TCGArgConstraint *opcode_args_ct(const TCGOp *op)
{
    return op_args_ct(op->opc, TCGOP_TYPE(op), TCGOP_FLAGS(op));
}

bool tcg_op_imm_match(TCGOpcode opc, TCGType type, tcg_target_ulong imm)
{
    const TCGArgConstraint *args_ct = op_args_ct(opc, type, 0);
    const TCGOpDef *def = &tcg_op_defs[opc];

    tcg_debug_assert(def->nb_oargs == 1);
    tcg_debug_assert(def->nb_iargs == 2);
    return tcg_target_const_match(imm, args_ct[2].ct, type, 0, 0);
}

static void remove_label_use(TCGOp *op, int idx)
{
    TCGLabel *label = arg_label(op->args[idx]);
    TCGLabelUse *use;

    QSIMPLEQ_FOREACH(use, &label->branches, next) {
        if (use->op == op) {
            QSIMPLEQ_REMOVE(&label->branches, use, TCGLabelUse, next);
            return;
        }
    }
    g_assert_not_reached();
}

void tcg_op_remove(TCGContext *s, TCGOp *op)
{
    switch (op->opc) {
    case INDEX_op_br:
        remove_label_use(op, 0);
        break;
    case INDEX_op_brcond:
        remove_label_use(op, 3);
        break;
    default:
        break;
    }

    QTAILQ_REMOVE(&s->ops, op, link);
    QTAILQ_INSERT_TAIL(&s->free_ops, op, link);
    s->nb_ops--;
}

void tcg_remove_ops_after(TCGOp *op)
{
    TCGContext *s = tcg_ctx;

    while (true) {
        TCGOp *last = tcg_last_op();
        if (last == op) {
            return;
        }
        tcg_op_remove(s, last);
    }
}

static TCGOp *tcg_op_alloc(TCGOpcode opc, unsigned nargs)
{
    TCGContext *s = tcg_ctx;
    TCGOp *op = NULL;

    if (unlikely(!QTAILQ_EMPTY(&s->free_ops))) {
        QTAILQ_FOREACH(op, &s->free_ops, link) {
            if (nargs <= op->nargs) {
                QTAILQ_REMOVE(&s->free_ops, op, link);
                nargs = op->nargs;
                goto found;
            }
        }
    }

    /* Most opcodes have 3 or 4 operands: reduce fragmentation. */
    nargs = MAX(4, nargs);
    op = tcg_malloc(sizeof(TCGOp) + sizeof(TCGArg) * nargs);

 found:
    memset(op, 0, offsetof(TCGOp, link));
    op->opc = opc;
    op->nargs = nargs;

    /* Check for bitfield overflow. */
    tcg_debug_assert(op->nargs == nargs);

    s->nb_ops++;
    return op;
}

TCGOp *tcg_emit_op(TCGOpcode opc, unsigned nargs)
{
    TCGOp *op = tcg_op_alloc(opc, nargs);

    if (tcg_ctx->emit_before_op) {
        QTAILQ_INSERT_BEFORE(tcg_ctx->emit_before_op, op, link);
    } else {
        QTAILQ_INSERT_TAIL(&tcg_ctx->ops, op, link);
    }
    return op;
}

TCGOp *tcg_op_insert_before(TCGContext *s, TCGOp *old_op,
                            TCGOpcode opc, TCGType type, unsigned nargs)
{
    TCGOp *new_op = tcg_op_alloc(opc, nargs);

    TCGOP_TYPE(new_op) = type;
    QTAILQ_INSERT_BEFORE(old_op, new_op, link);
    return new_op;
}

TCGOp *tcg_op_insert_after(TCGContext *s, TCGOp *old_op,
                           TCGOpcode opc, TCGType type, unsigned nargs)
{
    TCGOp *new_op = tcg_op_alloc(opc, nargs);

    TCGOP_TYPE(new_op) = type;
    QTAILQ_INSERT_AFTER(&s->ops, old_op, new_op, link);
    return new_op;
}

static void move_label_uses(TCGLabel *to, TCGLabel *from)
{
    TCGLabelUse *u;

    QSIMPLEQ_FOREACH(u, &from->branches, next) {
        TCGOp *op = u->op;
        switch (op->opc) {
        case INDEX_op_br:
            op->args[0] = label_arg(to);
            break;
        case INDEX_op_brcond:
            op->args[3] = label_arg(to);
            break;
        default:
            g_assert_not_reached();
        }
    }

    QSIMPLEQ_CONCAT(&to->branches, &from->branches);
}

/* Reachable analysis : remove unreachable code.  */
static void __attribute__((noinline))
reachable_code_pass(TCGContext *s)
{
    TCGOp *op, *op_next, *op_prev;
    bool dead = false;

    QTAILQ_FOREACH_SAFE(op, &s->ops, link, op_next) {
        bool remove = dead;
        TCGLabel *label;

        switch (op->opc) {
        case INDEX_op_set_label:
            label = arg_label(op->args[0]);

            /*
             * Note that the first op in the TB is always a load,
             * so there is always something before a label.
             */
            op_prev = QTAILQ_PREV(op, link);

            /*
             * If we find two sequential labels, move all branches to
             * reference the second label and remove the first label.
             * Do this before branch to next optimization, so that the
             * middle label is out of the way.
             */
            if (op_prev->opc == INDEX_op_set_label) {
                move_label_uses(label, arg_label(op_prev->args[0]));
                tcg_op_remove(s, op_prev);
                op_prev = QTAILQ_PREV(op, link);
            }

            /*
             * Optimization can fold conditional branches to unconditional.
             * If we find a label which is preceded by an unconditional
             * branch to next, remove the branch.  We couldn't do this when
             * processing the branch because any dead code between the branch
             * and label had not yet been removed.
             */
            if (op_prev->opc == INDEX_op_br &&
                label == arg_label(op_prev->args[0])) {
                tcg_op_remove(s, op_prev);
                /* Fall through means insns become live again.  */
                dead = false;
            }

            if (QSIMPLEQ_EMPTY(&label->branches)) {
                /*
                 * While there is an occasional backward branch, virtually
                 * all branches generated by the translators are forward.
                 * Which means that generally we will have already removed
                 * all references to the label that will be, and there is
                 * little to be gained by iterating.
                 */
                remove = true;
            } else {
                /* Once we see a label, insns become live again.  */
                dead = false;
                remove = false;
            }
            break;

        case INDEX_op_br:
        case INDEX_op_exit_tb:
        case INDEX_op_goto_ptr:
            /* Unconditional branches; everything following is dead.  */
            dead = true;
            break;

        case INDEX_op_call:
            /* Notice noreturn helper calls, raising exceptions.  */
            if (tcg_call_flags(op) & TCG_CALL_NO_RETURN) {
                dead = true;
            }
            break;

        case INDEX_op_insn_start:
            /* Never remove -- we need to keep these for unwind.  */
            remove = false;
            break;

        default:
            break;
        }

        if (remove) {
            tcg_op_remove(s, op);
        }
    }
}

#define TS_DEAD  1
#define TS_MEM   2

#define IS_DEAD_ARG(n)   (arg_life & (DEAD_ARG << (n)))
#define NEED_SYNC_ARG(n) (arg_life & (SYNC_ARG << (n)))

/* For liveness_pass_1, the register preferences for a given temp.  */
static inline TCGRegSet *la_temp_pref(TCGTemp *ts)
{
    return ts->state_ptr;
}

/* For liveness_pass_1, reset the preferences for a given temp to the
 * maximal regset for its type.
 */
static inline void la_reset_pref(TCGTemp *ts)
{
    *la_temp_pref(ts)
        = (ts->state == TS_DEAD ? 0 : tcg_target_available_regs[ts->type]);
}

static bool op_is_loop_exit(const TCGOp *op)
{
#ifdef TCG_TARGET_HAS_loop_tb
    const TCGOp *next = QTAILQ_NEXT(op, link);

    return op->opc == INDEX_op_brcond &&
           next && next->opc == INDEX_op_loop_back;
#else
    return false;
#endif
}

/* liveness analysis: end of function: all temps are dead, and globals
   should be in memory. */
static void la_func_end(TCGContext *s, int ng, int nt)
{
    int i;

    for (i = 0; i < ng; ++i) {
        s->temps[i].state = TS_DEAD | TS_MEM;
        la_reset_pref(&s->temps[i]);
    }
    for (i = ng; i < nt; ++i) {
        s->temps[i].state = TS_DEAD;
        la_reset_pref(&s->temps[i]);
    }
}

/* liveness analysis: end of basic block: all temps are dead, globals
   and local temps should be in memory. */
static void la_bb_end(TCGContext *s, int ng, int nt)
{
    int i;

    for (i = 0; i < nt; ++i) {
        TCGTemp *ts = &s->temps[i];
        int state;

        switch (ts->kind) {
        case TEMP_FIXED:
        case TEMP_GLOBAL:
        case TEMP_TB:
            state = TS_DEAD | TS_MEM;
            break;
        case TEMP_EBB:
        case TEMP_CONST:
            state = TS_DEAD;
            break;
        default:
            g_assert_not_reached();
        }
        ts->state = state;
        la_reset_pref(ts);
    }
}

/* liveness analysis: sync globals back to memory.  */
static void la_global_sync(TCGContext *s, int ng)
{
    int i;

    for (i = 0; i < ng; ++i) {
        int state = s->temps[i].state;
        s->temps[i].state = state | TS_MEM;
        if (state == TS_DEAD) {
            /* If the global was previously dead, reset prefs.  */
            la_reset_pref(&s->temps[i]);
        }
    }
}

/*
 * liveness analysis: globals must have their value available, either in
 * memory or in a register.
 */
static void la_global_live(TCGContext *s, int ng)
{
    for (int i = 0; i < ng; ++i) {
        if (s->temps[i].state == TS_DEAD) {
            s->temps[i].state = 0;
            la_reset_pref(&s->temps[i]);
        }
    }
}

/*
 * liveness analysis: conditional branch: all temps are dead unless
 * explicitly live-across-conditional-branch, globals and local temps
 * should be synced.
 */
static void la_bb_sync(TCGContext *s, int ng, int nt)
{
    la_global_sync(s, ng);

    for (int i = ng; i < nt; ++i) {
        TCGTemp *ts = &s->temps[i];
        int state;

        switch (ts->kind) {
        case TEMP_TB:
            state = ts->state;
            ts->state = state | TS_MEM;
            if (state != TS_DEAD) {
                continue;
            }
            break;
        case TEMP_EBB:
        case TEMP_CONST:
            continue;
        default:
            g_assert_not_reached();
        }
        la_reset_pref(&s->temps[i]);
    }
}

/* liveness analysis: the jump back to the start of the TB. */
static void la_loop_back(TCGContext *s)
{
#ifdef TCG_TARGET_HAS_loop_tb
    for (int i = 0; i < s->nb_loop_regs; i++) {
        TCGTemp *ts = s->loop_regs[i].ts;

        ts->state = s->loop_regs[i].dirty ? 0 : TS_MEM;
        la_reset_pref(ts);
    }
#endif
}

/* liveness analysis: the conditional branch that ends such a loop. */
static void la_loop_exit(TCGContext *s, int ng, int nt)
{
    la_bb_sync(s, ng, nt);
#ifdef TCG_TARGET_HAS_loop_tb
    for (int i = 0; i < s->nb_loop_regs; i++) {
        if (s->loop_regs[i].dirty) {
            s->loop_regs[i].ts->state &= ~TS_MEM;
        }
    }
#endif
}

/* liveness analysis: sync globals back to memory and kill.  */
static void la_global_kill(TCGContext *s, int ng)
{
    int i;

    for (i = 0; i < ng; i++) {
        s->temps[i].state = TS_DEAD | TS_MEM;
        la_reset_pref(&s->temps[i]);
    }
}

/* liveness analysis: note live globals crossing calls.  */
static void la_cross_call(TCGContext *s, int nt)
{
    TCGRegSet mask = ~tcg_target_call_clobber_regs;
    int i;

    for (i = 0; i < nt; i++) {
        TCGTemp *ts = &s->temps[i];
        if (!(ts->state & TS_DEAD)) {
            TCGRegSet *pset = la_temp_pref(ts);
            TCGRegSet set = *pset;

            set &= mask;
            /* If the combination is not possible, restart.  */
            if (set == 0) {
                set = tcg_target_available_regs[ts->type] & mask;
            }
            *pset = set;
        }
    }
}

/*
 * Whether @op clobbers the call-clobbered registers.  A guest load or
 * store is marked as a call because its slow path calls a helper; a
 * backend that can tell when there is no slow path says so.
 */
static bool op_call_clobber(TCGContext *s, const TCGOp *op,
                            const TCGOpDef *def)
{
    if (!(def->flags & TCG_OPF_CALL_CLOBBER)) {
        return false;
    }
#ifdef TCG_TARGET_HAS_INLINE_QEMU_LDST
    if (op->opc == INDEX_op_qemu_ld || op->opc == INDEX_op_qemu_st) {
        MemOpIdx oi = op->args[def->nb_oargs + def->nb_iargs];
        return tcg_target_qemu_ldst_may_call(s, get_memop(oi));
    }
#endif
    return true;
}

/*
 * Whether @op is a guest load or store that may leave globals in host
 * registers only, with tcg_record_lazy_globals() noting where they are.
 * If the access faults, tcg_restore_lazy_globals() writes them to env.
 */
#ifdef TCG_TARGET_HAS_INLINE_QEMU_LDST
bool tcg_lazy_globals;
bool tcg_addr32_ofs;
#endif

static bool op_lazy_globals(TCGContext *s, const TCGOp *op,
                            const TCGOpDef *def)
{
#ifdef TCG_TARGET_HAS_INLINE_QEMU_LDST
    if (tcg_lazy_globals && s->nb_indirects == 0 &&
        (op->opc == INDEX_op_qemu_ld || op->opc == INDEX_op_qemu_st) &&
        !op_call_clobber(s, op, def)) {
        MemOpIdx oi = op->args[def->nb_oargs + def->nb_iargs];
        return tcg_target_qemu_ldst_fault_keeps_regs(get_memop(oi));
    }
#endif
    return false;
}

/*
 * Guest code with few registers keeps values on its stack.  If a TB loads
 * 32 bits soon after it has stored them, at the same offset from the same
 * register, and no store in between may have changed them, take the value
 * from a host register.  This saves the latency of the store and the load.
 * It does not pay off for loads much later, or that only repeat a load.
 *
 * This may reorder the load with earlier ones, so it is only for guests with
 * a weak memory model, and no barrier may be in between.  Even those do not
 * let a load see an older value than an earlier load from the same address,
 * which may have seen another thread's store.  So no load in between may be
 * from that address either.  The load cannot fault, as the store did not.
 */
#ifdef TCG_TARGET_HAS_guest_slots
typedef struct GuestSlot {
    TCGTemp *base;      /* NULL if unused */
    uint32_t base_gen;
    int32_t ofs;
    MemOp opc;
    TCGTemp *val;       /* has the value, if at generation val_gen */
    uint32_t val_gen;
    TCGTemp *copy;      /* has the value too, if not NULL */
    TCGOp *def;         /* the store */
    int pos;            /* the position of the store */
    int from;           /* the position of the store or last use of @copy */
} GuestSlot;

static bool guest_slot_overlap(const GuestSlot *e, int32_t ofs, unsigned size)
{
    /* The same page may be mapped more than once. */
    uint32_t d = (ofs - e->ofs) & 0xfff;

    return d < 4 || d > 0x1000 - size;
}

static void guest_slot_mov(TCGOp *mov, TCGArg dst, TCGArg src)
{
    mov->args[0] = dst;
    mov->args[1] = src;
}

/* Return a temp with the value of @e at @pos, or NULL. */
static TCGTemp *guest_slot_value(TCGContext *s, GuestSlot *e, int pos,
                                 const uint32_t *gen, uint8_t *copies)
{
    enum { MAX_COPIES = 8 };

    if (gen[temp_idx(e->val)] == e->val_gen) {
        return e->val;
    }
    for (int i = e->from; i < pos; i++) {
        if (copies[i] >= MAX_COPIES) {
            return NULL;
        }
    }
    if (!e->copy) {
        if (s->nb_temps >= TCG_MAX_TEMPS - 64) {
            return NULL;
        }
        e->copy = tcg_temp_new_internal(TCG_TYPE_I32, TEMP_EBB);
        guest_slot_mov(tcg_op_insert_before(s, e->def, INDEX_op_mov,
                                            TCG_TYPE_I32, 2),
                       temp_arg(e->copy), e->def->args[0]);
    }
    for (int i = e->from; i < pos; i++) {
        copies[i]++;
    }
    e->from = pos;
    return e->copy;
}
#endif

static void guest_slot_pass(TCGContext *s)
{
#ifdef TCG_TARGET_HAS_guest_slots
    enum { MAX_SLOTS = 64, MAX_DISTANCE = 200 };
    const MemOp align_mask = MO_AMASK | MO_ALIGN_TLB_ONLY;
    GuestSlot slot[MAX_SLOTS];
    int nb_slots = 0, next_slot = 0, pos = 0;
    uint32_t *gen;
    uint8_t *copies;
    TCGOp *op, *next;

    if (tcg_use_softmmu || s->addr_type != TCG_TYPE_I32 || s->guest_mo ||
        s->loop_op) {
        return;
    }
#ifdef CONFIG_PLUGIN
    if (s->plugin_tb) {
        return;
    }
#endif

    /* The number of writes to each temp so far. */
    gen = tcg_malloc(sizeof(*gen) * s->nb_temps);
    memset(gen, 0, sizeof(*gen) * s->nb_temps);
    /* The number of copies that are live at each position. */
    copies = tcg_malloc(s->nb_ops + 1);
    memset(copies, 0, s->nb_ops + 1);

    QTAILQ_FOREACH_SAFE(op, &s->ops, link, next) {
        const TCGOpDef *def = &tcg_op_defs[op->opc];
        int nb_o = def->nb_oargs;
        bool is_ld = false;

        pos++;
        switch (op->opc) {
        case INDEX_op_insn_start:
            continue;
        case INDEX_op_discard:
            nb_o = 1;
            break;
        case INDEX_op_call:
            nb_o = TCGOP_CALLO(op);
            if (!(tcg_call_flags(op) & TCG_CALL_NO_SIDE_EFFECTS)) {
                nb_slots = 0;
            }
            if (!(tcg_call_flags(op) & (TCG_CALL_NO_WRITE_GLOBALS |
                                        TCG_CALL_NO_READ_GLOBALS))) {
                for (int i = 0; i < s->nb_globals; i++) {
                    gen[i]++;
                }
            }
            break;

        case INDEX_op_qemu_ld:
            is_ld = true;
            /* fall through */
        case INDEX_op_qemu_st:
        case INDEX_op_qemu_st2:
        {
            int a = op->opc == INDEX_op_qemu_st2 ? 2 : 1;
            TCGTemp *base = arg_temp(op->args[a]);
            uint32_t base_gen = gen[temp_idx(base)];
            uint64_t oi = op->args[a + 1];
            MemOp opc = get_memop(oi);
            int32_t ofs = oi >> 32;
            bool word = (opc & MO_SIZE) == MO_32 &&
                        TCGOP_TYPE(op) == TCG_TYPE_I32;
            TCGTemp *val = NULL;

            for (int i = 0; i < nb_slots; i++) {
                GuestSlot *e = &slot[i];
                bool same = e->base == base && e->base_gen == base_gen;

                if (!e->base) {
                    continue;
                }
                if (!is_ld) {
                    if (!same || guest_slot_overlap(e, ofs, memop_size(opc))) {
                        e->base = NULL;
                    }
                } else if (same && word && e->ofs == ofs &&
                           !((e->opc ^ opc) & MO_BSWAP) &&
                           memop_alignment_bits(opc) <=
                           memop_alignment_bits(e->opc) &&
                           pos - e->pos <= MAX_DISTANCE) {
                    val = guest_slot_value(s, e, pos, gen, copies);
                    break;
                }
            }
            if (val) {
                guest_slot_mov(tcg_op_insert_before(s, op, INDEX_op_mov,
                                                    TCG_TYPE_I32, 2),
                               op->args[0], temp_arg(val));
                gen[temp_idx(arg_temp(op->args[0]))]++;
                tcg_op_remove(s, op);
                continue;
            }
            if (is_ld) {
                for (int i = 0; i < nb_slots; i++) {
                    GuestSlot *e = &slot[i];

                    if (e->base != base || e->base_gen != base_gen ||
                        guest_slot_overlap(e, ofs, memop_size(opc))) {
                        e->base = NULL;
                    }
                }
            }
            if (!is_ld && word) {
                TCGTemp *src = arg_temp(op->args[0]);
                int i = nb_slots < MAX_SLOTS ? nb_slots++
                                             : next_slot++ % MAX_SLOTS;

                slot[i] = (GuestSlot){
                    .base = base, .base_gen = base_gen, .ofs = ofs,
                    .opc = opc & (align_mask | MO_BSWAP | MO_SIZE),
                    .val = src, .val_gen = gen[temp_idx(src)],
                    .def = op, .pos = pos, .from = pos,
                };
            }
            break;
        }

        case INDEX_op_qemu_ld2:
        case INDEX_op_mb:
        case INDEX_op_set_label:
        case INDEX_op_qemu_cmpxchg:
        case INDEX_op_qemu_xadd:
            nb_slots = 0;
            break;

        default:
            if ((def->flags & TCG_OPF_BB_END) &&
                !(def->flags & TCG_OPF_COND_BRANCH)) {
                nb_slots = 0;
            }
            break;
        }

        for (int i = 0; i < nb_o; i++) {
            gen[temp_idx(arg_temp(op->args[i]))]++;
        }
    }
#endif
}

#ifdef TCG_TARGET_HAS_loop_tb
static TCGArg loop_const(TCGContext *s, int64_t val)
{
    return temp_arg(tcg_constant_internal(TCG_TYPE_I32, val));
}

static TCGOp *loop_op3(TCGContext *s, TCGOp *before, TCGOpcode opc,
                       TCGArg o, TCGArg a, TCGArg b)
{
    TCGOp *op = tcg_op_insert_before(s, before, opc, TCG_TYPE_I32, 3);

    op->args[0] = o;
    op->args[1] = a;
    op->args[2] = b;
    return op;
}

static void loop_mov(TCGContext *s, TCGOp *before, TCGArg o, TCGArg a)
{
    TCGOp *op = tcg_op_insert_before(s, before, INDEX_op_mov,
                                     TCG_TYPE_I32, 2);

    op->args[0] = o;
    op->args[1] = a;
}

/* Is @op "args[0] = x OPC y" for I32, in either order? */
static bool loop_op_is(const TCGOp *op, TCGOpcode opc, TCGArg x, TCGArg y)
{
    return op && op->opc == opc && TCGOP_TYPE(op) == TCG_TYPE_I32 &&
           ((op->args[1] == x && op->args[2] == y) ||
            (op->args[1] == y && op->args[2] == x));
}

static TCGOp *loop_next_op(TCGOp *op)
{
    do {
        op = QTAILQ_NEXT(op, link);
    } while (op && op->opc == INDEX_op_insn_start);
    return op;
}

/* Before @before, compute the flags of the last iteration. */
static void loop_out_cmp(TCGContext *s, TCGOp *before, TCGArg a, TCGArg b,
                         bool wrote_a)
{
    TCGArg n = temp_arg(&s->temps[s->loop_cmp.n]);
    TCGArg v = temp_arg(&s->temps[s->loop_cmp.v]);
    TCGArg t = temp_arg(tcg_temp_new_internal(TCG_TYPE_I32, TEMP_EBB));
    TCGArg x = temp_arg(tcg_temp_new_internal(TCG_TYPE_I32, TEMP_EBB));
    TCGOp *op;

    if (wrote_a) {
        loop_op3(s, before, INDEX_op_add, t, a, b);
    } else {
        loop_mov(s, before, t, a);
    }
    if (arg_temp(b)->kind == TEMP_CONST) {
        loop_op3(s, before, INDEX_op_add, n, t,
                 loop_const(s, -(int32_t)arg_temp(b)->val));
    } else {
        loop_op3(s, before, INDEX_op_sub, n, t, b);
    }
    loop_mov(s, before, temp_arg(&s->temps[s->loop_cmp.z]), n);
    op = tcg_op_insert_before(s, before, INDEX_op_setcond, TCG_TYPE_I32, 4);
    op->args[0] = temp_arg(&s->temps[s->loop_cmp.c]);
    op->args[1] = t;
    op->args[2] = b;
    op->args[3] = TCG_COND_GEU;
    loop_op3(s, before, INDEX_op_xor, v, n, t);
    loop_op3(s, before, INDEX_op_xor, x, t, b);
    loop_op3(s, before, INDEX_op_and, v, v, x);
    if (!s->loop_turn_cmp) {
        loop_op3(s, before, INDEX_op_st, loop_const(s, 0),
                 tcgv_ptr_arg(tcg_env), s->loop_cmp.offset);
    }
}

/*
 * If a loop ends with a compare and a branch, and nothing else in it uses
 * the flags, then compute them only when the loop ends.  Each iteration
 * notes in env what it compared: if a guest access faults in a later one,
 * the target computes the flags from that, as both values are still there.
 *
 * If every access in the loop has a record for the fault handler, which is
 * so unless @needs_env, then the note can go there instead.  The handler
 * needs to know if this is the first iteration, see loop_turn_cmp.
 */
static void loop_cmp_pass(TCGContext *s, TCGOp *head, TCGOp *back,
                          const bool *first, bool *written, bool needs_env)
{
    const int flags[4] = {
        s->loop_cmp.n, s->loop_cmp.z, s->loop_cmp.c, s->loop_cmp.v
    };
    TCGArg n = temp_arg(&s->temps[s->loop_cmp.n]);
    TCGArg z = temp_arg(&s->temps[s->loop_cmp.z]);
    TCGArg c = temp_arg(&s->temps[s->loop_cmp.c]);
    TCGArg v = temp_arg(&s->temps[s->loop_cmp.v]);
    TCGOp *brcond = QTAILQ_PREV(back, link);
    TCGOp *exit = QTAILQ_NEXT(back, link);
    TCGOp *sub, *op, *last, *next;
    TCGTemp *tmp[4], *ta, *tb;
    TCGArg a, b, x;
    bool wrote_a = false, done = false, only_nz = true;
    uint32_t desc;
    int64_t val;
    TCGLabel *l;

    if (!s->loop_cmp.offset || !op_is_loop_exit(brcond)) {
        return;
    }
    for (int i = 0; i < 4; i++) {
        if (first[flags[i]] || !written[flags[i]]) {
            return;
        }
    }

    /* The branch is the only one to its label, directly after the loop. */
    l = arg_label(brcond->args[3]);
    while (exit && exit->opc != INDEX_op_set_label) {
        exit = QTAILQ_NEXT(exit, link);
    }
    if (!exit || arg_label(exit->args[0]) != l ||
        QSIMPLEQ_EMPTY(&l->branches) ||
        QSIMPLEQ_NEXT(QSIMPLEQ_FIRST(&l->branches), next)) {
        return;
    }

    /* Find the compare: the last op that sets N. */
    for (sub = brcond; sub != head; sub = QTAILQ_PREV(sub, link)) {
        const TCGOpDef *def = &tcg_op_defs[sub->opc];

        if (sub->opc == INDEX_op_insn_start) {
            continue;
        }
        if (sub != brcond && (def->flags & (TCG_OPF_SIDE_EFFECTS |
                                            TCG_OPF_BB_END |
                                            TCG_OPF_COND_BRANCH))) {
            return;
        }
        if (def->nb_oargs && sub->args[0] == n) {
            break;
        }
    }
    if (sub == head || TCGOP_TYPE(sub) != TCG_TYPE_I32) {
        return;
    }
    a = sub->args[1];
    b = sub->args[2];
    if (sub->opc == INDEX_op_add && arg_temp(b)->kind == TEMP_CONST) {
        b = loop_const(s, -(int32_t)arg_temp(b)->val);
    } else if (sub->opc != INDEX_op_sub) {
        return;
    }
    ta = arg_temp(a);
    tb = arg_temp(b);
    val = tb->kind == TEMP_CONST ? tb->val : tb->mem_offset;
    if (ta->kind != TEMP_GLOBAL || ta->mem_offset > TCG_LOOP_CMP_MAX ||
        ta->mem_offset < 0 || val < 0 || val > TCG_LOOP_CMP_MAX ||
        (tb->kind != TEMP_CONST && tb->kind != TEMP_GLOBAL) || ta == tb) {
        return;
    }

    /* The flags are those of gen_sub_CC(). */
    op = loop_next_op(sub);
    if (op->opc != INDEX_op_mov || op->args[0] != z || op->args[1] != n) {
        return;
    }
    op = loop_next_op(op);
    if (op->opc != INDEX_op_setcond || TCGOP_TYPE(op) != TCG_TYPE_I32 ||
        op->args[0] != c || op->args[1] != a) {
        return;
    }
    if (!(op->args[3] == TCG_COND_GEU && op->args[2] == b) &&
        !(op->args[3] == TCG_COND_NE && op->args[2] == loop_const(s, 0) &&
          b == loop_const(s, 1))) {
        return;
    }
    op = loop_next_op(op);
    if (!loop_op_is(op, INDEX_op_xor, n, a) || op->args[0] != v) {
        return;
    }
    op = loop_next_op(op);
    if (!loop_op_is(op, INDEX_op_xor, a, b) ||
        arg_temp(op->args[0])->kind == TEMP_GLOBAL) {
        return;
    }
    if (!loop_op_is(loop_next_op(op), INDEX_op_and, v, op->args[0]) ||
        loop_next_op(op)->args[0] != v) {
        return;
    }
    last = loop_next_op(op);
    x = op->args[0];

    /*
     * After the compare, nothing but the one register that gets the
     * difference may change.  Before it, the values compared may only
     * change after the last access that can fault.
     */
    for (op = loop_next_op(last); op != back; op = loop_next_op(op)) {
        const TCGOpDef *def = &tcg_op_defs[op->opc];

        for (int i = 0; i < def->nb_iargs; i++) {
            TCGArg in = op->args[def->nb_oargs + i];

            only_nz &= in != c && in != v && in != x;
        }
        for (int i = 0; i < def->nb_oargs; i++) {
            TCGArg o = op->args[i];

            if (o == n || o == z || o == c || o == v || o == b) {
                return;
            }
            if (o == a) {
                if (wrote_a || op->opc != INDEX_op_mov ||
                    TCGOP_TYPE(op) != TCG_TYPE_I32 ||
                    (op->args[1] != n && op->args[1] != z)) {
                    return;
                }
                wrote_a = true;
            }
        }
    }
    for (op = QTAILQ_PREV(sub, link); ; op = QTAILQ_PREV(op, link)) {
        const TCGOpDef *def = &tcg_op_defs[op->opc];

        if (op->opc != INDEX_op_insn_start) {
            if (def->flags & (TCG_OPF_SIDE_EFFECTS | TCG_OPF_COND_BRANCH)) {
                done = true;
            }
            for (int i = 0; i < def->nb_oargs; i++) {
                TCGArg o = op->args[i];

                if (o == n || o == z || o == c || o == v ||
                    (done && (o == a || o == b))) {
                    return;
                }
            }
        }
        if (op == head) {
            break;
        }
    }

    /* In the loop, the flags are temporaries. */
    for (int i = 0; i < 4; i++) {
        tmp[i] = tcg_temp_new_internal(TCG_TYPE_I32, TEMP_EBB);
        written[flags[i]] = false;
    }
    if (wrote_a && only_nz) {
        /* Use the register itself for N and Z. */
        tmp[0] = tmp[1] = ta;
        do {
            op = loop_next_op(sub);
            done = op == last;
            tcg_op_remove(s, op);
        } while (!done);
    }
    for (op = sub; op != back; op = next) {
        const TCGOpDef *def = &tcg_op_defs[op->opc];

        next = loop_next_op(op);

        for (int i = 0; i < def->nb_oargs + def->nb_iargs; i++) {
            for (int j = 0; j < 4; j++) {
                if (op->args[i] == temp_arg(&s->temps[flags[j]])) {
                    op->args[i] = temp_arg(tmp[j]);
                    break;
                }
            }
        }
        if (op->opc == INDEX_op_mov && op->args[0] == op->args[1]) {
            tcg_op_remove(s, op);
        }
    }
    desc = TCG_LOOP_CMP_VALID | (wrote_a ? TCG_LOOP_CMP_WROTE_A : 0) |
           (tb->kind == TEMP_CONST ? TCG_LOOP_CMP_CONST : 0) |
           ta->mem_offset << 3 | (uint32_t)val << 17;
#ifdef TCG_TARGET_HAS_loop_turn_reg
    if (!needs_env) {
        s->loop_turn_cmp = desc;
    }
#endif
    if (!s->loop_turn_cmp) {
        loop_op3(s, brcond, INDEX_op_st, loop_const(s, (int32_t)desc),
                 tcgv_ptr_arg(tcg_env), s->loop_cmp.offset);
    }

    /* When the loop ends, and at a request to exit. */
    loop_out_cmp(s, QTAILQ_NEXT(exit, link), a, b, wrote_a);
    s->loop_req = gen_new_label();
    s->loop_req->present = true;
    op = tcg_op_insert_after(s, QTAILQ_LAST(&s->ops), INDEX_op_set_label,
                             0, 1);
    op->args[0] = label_arg(s->loop_req);
    op = tcg_op_insert_after(s, op, INDEX_op_br, 0, 1);
    op->args[0] = label_arg(s->exitreq_label);
    loop_out_cmp(s, op, a, b, wrote_a);
}
#endif

/*
 * A TB that jumps to its own start normally stores the guest registers that
 * it has changed, jumps, and loads them again.  Keep them in host registers
 * instead: INDEX_op_loop_head loads them, and INDEX_op_loop_back moves them
 * to the same registers and jumps to the code after the loads.
 *
 * A guest load or store that faults finds them with tcg_lazy_globals.  They
 * are saved when the loop ends by the conditional branch directly before
 * loop_back, or by a request to exit, on separate paths.
 *
 * A register that each iteration writes before it reads it must be there until
 * then, as an access that faults before that needs the value from the previous
 * iteration.  If that is not for long, it may take one of the registers that
 * are otherwise left for temporaries.
 *
 * An op that needs the globals in env gets them from the last op that wrote
 * them.  If that may be in the previous iteration, then store the global in
 * each iteration as before, but still do not load it.
 */
static void loop_pass(TCGContext *s)
{
    s->gen_tb->loops = false;
#ifdef TCG_TARGET_HAS_loop_tb
    enum { MAX_BRIEF = 2 };
    TCGOp *back = s->loop_op, *op, *next, *head;
    bool *first, *written, *stale, *constant, needs_env = false;
    int nb = 0, max, pos = 0;
    int *start, *end;

    s->nb_loop_regs = 0;
    s->loop_exit = NULL;
    s->loop_req = s->exitreq_label;
#ifdef TCG_TARGET_HAS_loop_turn_reg
    if (s->loop_top && s->loop_turn_cmp) {
        /* The last translation was given up within the loop. */
        tcg_regset_reset_reg(s->reserved_regs, s->loop_turn_reg);
    }
#endif
    s->loop_top = NULL;
    s->loop_turn_cmp = 0;
    if (!back) {
        return;
    }

    head = QTAILQ_FIRST(&s->ops);
    while (head && head->opc != INDEX_op_insn_start) {
        head = QTAILQ_NEXT(head, link);
    }
    if (!head || s->nb_indirects) {
        goto fail;
    }

    first = tcg_malloc(4 * s->nb_globals * sizeof(bool));
    memset(first, 0, 4 * s->nb_globals * sizeof(bool));
    written = first + s->nb_globals;
    stale = written + s->nb_globals;
    constant = stale + s->nb_globals;
    start = tcg_malloc(2 * s->nb_globals * sizeof(int));
    end = start + s->nb_globals;

    for (op = head; op != back; op = QTAILQ_NEXT(op, link)) {
        const TCGOpDef *def;
        int i;

        if (!op) {
            goto fail; /* loop_back was unreachable, and is gone */
        }
        def = &tcg_op_defs[op->opc];
        if (op->opc == INDEX_op_insn_start) {
            continue;
        }
        if (op->opc == INDEX_op_discard) {
            goto fail;
        }
        if (op->opc == INDEX_op_call ||
            ((def->flags & (TCG_OPF_BB_END | TCG_OPF_BB_EXIT)) &&
             !(def->flags & TCG_OPF_COND_BRANCH)) ||
            op_call_clobber(s, op, def)) {
            goto fail;
        }
        for (i = def->nb_oargs; i < def->nb_oargs + def->nb_iargs; i++) {
            size_t idx = temp_idx(arg_temp(op->args[i]));

            if (idx < s->nb_globals && !written[idx]) {
                first[idx] = true;
            }
        }
        if ((def->flags & (TCG_OPF_SIDE_EFFECTS | TCG_OPF_COND_BRANCH)) &&
            !op_lazy_globals(s, op, def) &&
            !((def->flags & TCG_OPF_COND_BRANCH) &&
              QTAILQ_NEXT(op, link) == back)) {
            needs_env = true;
        }
        for (i = 0; i < def->nb_oargs; i++) {
            size_t idx = temp_idx(arg_temp(op->args[i]));

            if (idx < s->nb_globals && !written[idx]) {
                written[idx] = true;
                stale[idx] = needs_env;
                start[idx] = pos;
            }
            if (idx < s->nb_globals) {
                end[idx] = pos;
                constant[idx] = op->opc == INDEX_op_mov &&
                    arg_temp(op->args[1])->kind == TEMP_CONST;
            }
        }
        pos++;
    }

    loop_cmp_pass(s, head, back, first, written, needs_env);

    max = ctpop64(tcg_target_available_regs[TCG_TYPE_I64] &
                  ~s->reserved_regs) - TCG_TARGET_LOOP_SCRATCH_REGS -
          (s->loop_turn_cmp != 0);
    for (int pass = 0; pass < 4; pass++) {
        int lim = max + (pass == 1 ? MAX_BRIEF : 0);

        for (int i = 0; i < s->nb_globals && nb < lim; i++) {
            TCGTemp *ts = &s->temps[i];
            /*
             * What would be loaded and stored, then what would be stored and
             * takes a register for a small part of the loop only, then what
             * would be loaded, then what would be stored.
             */
            int want = first[i] ? (written[i] ? 0 : 2) : (written[i] ? 3 : 4);
            if (want == 3 && !constant[i] &&
                start[i] + pos - end[i] < pos / 3) {
                want = 1;
            }

            if (want == pass && ts->kind == TEMP_GLOBAL &&
                ts->type <= TCG_TYPE_I64 && !(!first[i] && stale[i])) {
                s->loop_regs[nb].ts = ts;
                s->loop_regs[nb].dirty = written[i] && !stale[i];
                nb++;
            }
        }
    }
    s->nb_loop_regs = nb;
    s->gen_tb->loops = true;

    tcg_op_insert_before(s, head, INDEX_op_loop_head, 0, 0);
    /* Remove the goto_tb. */
    for (op = QTAILQ_NEXT(back, link);
         op && op->opc != INDEX_op_set_label; op = next) {
        next = QTAILQ_NEXT(op, link);
        if (op->opc != INDEX_op_insn_start) {
            tcg_op_remove(s, op);
        }
    }
    return;

 fail:
    QTAILQ_FOREACH_SAFE(op, &s->ops, link, next) {
        if (op->opc == INDEX_op_loop_back) {
            tcg_op_remove(s, op);
        }
    }
    s->loop_op = NULL;
#endif
}

/* The number of leading arguments of @op that are temps. */
static int tcg_op_nr_temp_args(const TCGOp *op)
{
    if (op->opc == INDEX_op_call) {
        return TCGOP_CALLO(op) + TCGOP_CALLI(op);
    }
    return tcg_op_defs[op->opc].nb_oargs + tcg_op_defs[op->opc].nb_iargs;
}

/*
 * Delete stores to env that a later store replaces before anything can read
 * them.  Vector guest registers live in env and not in TCG globals, so
 * without this each write of a scratch register costs a store.
 */
static void dead_store_pass(TCGContext *s)
{
    struct { intptr_t lo, hi; } dead[16];
    unsigned nb = 0, next = 0;
    TCGArg env = tcgv_ptr_arg(tcg_env);
    TCGOp *op, *prev;

    QTAILQ_FOREACH_REVERSE_SAFE(op, &s->ops, link, prev) {
        const TCGOpDef *def = &tcg_op_defs[op->opc];
        TCGType type = TCGOP_TYPE(op);
        intptr_t lo, hi;
        bool is_store = false;
        unsigned i;

        switch (op->opc) {
        case INDEX_op_insn_start:
        case INDEX_op_discard:
            continue;
        case INDEX_op_st:
        case INDEX_op_st_vec:
            is_store = true;
            /* fall through */
        case INDEX_op_ld:
        case INDEX_op_ld_vec:
            hi = tcg_type_size(type);
            break;
        case INDEX_op_st8:
            is_store = true;
            /* fall through */
        case INDEX_op_ld8u:
        case INDEX_op_ld8s:
            hi = 1;
            break;
        case INDEX_op_st16:
            is_store = true;
            /* fall through */
        case INDEX_op_ld16u:
        case INDEX_op_ld16s:
            hi = 2;
            break;
        case INDEX_op_st32:
            is_store = true;
            /* fall through */
        case INDEX_op_ld32u:
        case INDEX_op_ld32s:
            hi = 4;
            break;
        case INDEX_op_dupm_vec:
            hi = 1 << TCGOP_VECE(op);
            break;
        default:
            /* Calls, guest accesses and the end of a block see all of env. */
            if (op->opc == INDEX_op_call ||
                op->opc == INDEX_op_plugin_cb ||
                op->opc == INDEX_op_plugin_mem_cb ||
                (def->flags & (TCG_OPF_SIDE_EFFECTS | TCG_OPF_BB_END |
                               TCG_OPF_BB_EXIT | TCG_OPF_COND_BRANCH))) {
                nb = next = 0;
            }
            continue;
        }

        if (op->args[1] != env) {
            /* The address may still be within env. */
            if (!is_store) {
                nb = next = 0;
            }
            continue;
        }
        lo = op->args[2];
        hi += lo;

        if (!is_store) {
            for (i = 0; i < nb; i++) {
                if (lo < dead[i].hi && dead[i].lo < hi) {
                    dead[i].lo = dead[i].hi = 0;
                }
            }
            continue;
        }
        for (i = 0; i < nb; i++) {
            if (dead[i].lo <= lo && hi <= dead[i].hi) {
                break;
            }
        }
        if (i < nb) {
            tcg_op_remove(s, op);
        } else {
            i = next++ % ARRAY_SIZE(dead);
            nb = MIN(next, ARRAY_SIZE(dead));
            dead[i].lo = lo;
            dead[i].hi = hi;
        }
    }
}

/*
 * Fold "add tmp, base, const; qemu_ld/st val, tmp" into an access at
 * base + const, where the backend can encode that.  The offset is kept in
 * the high half of the MemOpIdx argument.  If nothing else uses @tmp,
 * liveness then deletes the add.
 * Also find the accesses that should load into a vector register.
 */
static void fold_ldst_offset_pass(TCGContext *s)
{
#ifdef TCG_TARGET_HAS_INLINE_QEMU_LDST
    TCGOp *op;

    if (tcg_use_softmmu || s->addr_type != TCG_TYPE_I64) {
        return;
    }
    QTAILQ_FOREACH(op, &s->ops, link) {
        const TCGOpDef *def = &tcg_op_defs[op->opc];
        int a = def->nb_oargs + def->nb_iargs - 1;
        TCGOp *prev;
        TCGTemp *ofs;

#ifdef TCG_TARGET_HAS_qemu_ld_to_vec
        if (op->opc == INDEX_op_pair_vec) {
            /* Load the halves straight into vector registers. */
            prev = op;
            for (int i = 0; i < 4 && (prev = QTAILQ_PREV(prev, link)); i++) {
                if (prev->opc == INDEX_op_qemu_ld &&
                    TCGOP_TYPE(prev) == TCG_TYPE_I64 &&
                    (prev->args[0] == op->args[1] ||
                     prev->args[0] == op->args[2]) &&
                    !op_call_clobber(s, prev, &tcg_op_defs[prev->opc]) &&
                    tcg_target_qemu_ld_to_vec(s, get_memop(prev->args[2]))) {
                    TCGOP_FLAGS(prev) |= TCGOP_QEMU_LD_TO_VEC;
                }
            }
            continue;
        }
#endif
        if (op->opc != INDEX_op_qemu_ld && op->opc != INDEX_op_qemu_st) {
            continue;
        }
        /* Memory ordering puts a barrier between the two in some guests. */
        prev = QTAILQ_PREV(op, link);
        while (prev && prev->opc == INDEX_op_mb) {
            prev = QTAILQ_PREV(prev, link);
        }
        if (!prev || prev->opc != INDEX_op_add ||
            TCGOP_TYPE(prev) != TCG_TYPE_I64 ||
            prev->args[0] != op->args[a] || prev->args[1] == op->args[a]) {
            continue;
        }
        ofs = arg_temp(prev->args[2]);
        if (ofs->kind == TEMP_CONST && !op_call_clobber(s, op, def) &&
            tcg_target_qemu_ldst_ofs_ok(get_memop(op->args[a + 1]), ofs->val)) {
            op->args[a] = prev->args[1];
            op->args[a + 1] = deposit64(op->args[a + 1], 32, 32, ofs->val);
        }
    }
#endif
}

/*
 * Forward pass that lets an operation take its input from further up:
 * - with TCG_TARGET_I32_ZERO_EXTENDED, the zero-extension of a 32-bit value
 *   is the 32-bit value itself,
 * - with TCG_TARGET_HAS_alu_sh, the shift by a constant of an operand
 *   becomes part of the operation,
 * - with tcg_addr32_ofs, the constant offset of a 32-bit guest address
 *   becomes part of the access, and an address that is known to be aligned
 *   is not checked again.
 * Liveness then deletes what has become unused.
 */
#ifdef TCG_TARGET_HAS_fold_inputs
typedef struct FoldInfo {
    uint32_t gen;       /* changes when the temp is written */
    uint32_t src_gen;
    TCGTemp *src;       /* NULL if nothing is known about the temp */
    TCGTemp *src2;      /* for INDEX_op_mul: temp = src * src2 */
    uint32_t src2_gen;
    TCGOpcode opc;      /* temp = src OPC imm */
    uint8_t align;      /* log2 of the known alignment */
    int32_t imm;
} FoldInfo;

#ifdef TCG_TARGET_HAS_alu_sh
/* Shifts of the second operand that the first can be swapped with. */
static bool fold_alu_sh_commutes(TCGOpcode opc)
{
    return opc != INDEX_op_sub && opc != INDEX_op_andc;
}
#endif

static void fold_addr32(TCGContext *s, TCGOp *op, FoldInfo *info)
{
    const TCGOpDef *def = &tcg_op_defs[op->opc];
    int a = def->nb_oargs + def->nb_iargs - 1;
    TCGTemp *addr = arg_temp(op->args[a]);
    FoldInfo *fi = &info[temp_idx(addr)];
    uint64_t oi = op->args[a + 1];
    MemOp opc = get_memop(oi);
    unsigned align = memop_alignment_bits(opc);
    int32_t ofs = 0;

    if (fi->src && fi->opc == INDEX_op_add &&
        fi->imm > -4096 && fi->imm < 4096 &&
        info[temp_idx(fi->src)].gen == fi->src_gen &&
        !op_call_clobber(s, op, def) &&
        tcg_target_qemu_ldst_ofs_ok(opc, fi->imm)) {
        ofs = fi->imm;
        addr = fi->src;
        fi = &info[temp_idx(addr)];
        op->args[a] = temp_arg(addr);
        oi = deposit64(oi, 32, 32, ofs);
    }
    if (align) {
        if (fi->align >= align) {
            /* If offset, then by a multiple of the alignment. */
            opc = (opc & ~MO_AMASK) | MO_UNALN;
            oi = deposit64(oi, 0, 32, make_memop_idx(opc, get_mmuidx(oi)));
        } else if (op->opc == INDEX_op_qemu_ld ||
                   op->opc == INDEX_op_qemu_st) {
            fi->align = align;
        }
    }
    op->args[a + 1] = oi;
}
#endif

static void fold_inputs_pass(TCGContext *s)
{
#ifdef TCG_TARGET_HAS_fold_inputs
    FoldInfo *info = tcg_malloc(sizeof(FoldInfo) * s->nb_temps);
    bool addr32 = !tcg_use_softmmu && tcg_addr32_ofs &&
                  s->addr_type == TCG_TYPE_I32;
    TCGOp *op;

    memset(info, 0, sizeof(FoldInfo) * s->nb_temps);
    QTAILQ_FOREACH(op, &s->ops, link) {
        const TCGOpDef *def = &tcg_op_defs[op->opc];
        TCGType type = TCGOP_TYPE(op);
        int nb_o = def->nb_oargs;
        TCGTemp *src = NULL, *src2 = NULL;
        TCGOpcode src_opc = 0;
        unsigned align = 0;
        int64_t imm = 0;
        int nb_zext = 0;

        switch (op->opc) {
        case INDEX_op_insn_start:
        case INDEX_op_discard:
            if (op->opc == INDEX_op_discard) {
                info[temp_idx(arg_temp(op->args[0]))].gen++;
            }
            continue;
        case INDEX_op_call:
            nb_o = TCGOP_CALLO(op);
            for (int i = 0; i < nb_o; i++) {
                FoldInfo *fi = &info[temp_idx(arg_temp(op->args[i]))];
                fi->gen++;
                fi->src = NULL;
                fi->align = 0;
            }
            if (!(tcg_call_flags(op) & (TCG_CALL_NO_WRITE_GLOBALS |
                                        TCG_CALL_NO_READ_GLOBALS))) {
                for (int i = 0; i < s->nb_globals; i++) {
                    info[i].gen++;
                    info[i].src = NULL;
                    info[i].align = 0;
                }
            }
            continue;
        case INDEX_op_add:
        case INDEX_op_sub:
        case INDEX_op_mul:
        case INDEX_op_and:
        case INDEX_op_or:
        case INDEX_op_xor:
        case INDEX_op_andc:
        case INDEX_op_deposit:
        case INDEX_op_brcond:
            nb_zext = 2;
            break;
        case INDEX_op_setcond:
            nb_zext = 2;
            break;
        case INDEX_op_shl:
        case INDEX_op_shr:
        case INDEX_op_sar:
        case INDEX_op_extract:
        case INDEX_op_extrh_i64_i32:
        case INDEX_op_st:
        case INDEX_op_qemu_st:
        case INDEX_op_qemu_cmpxchg: /* the address */
        case INDEX_op_qemu_xadd:
            nb_zext = 1;
            break;
        default:
            break;
        }

#ifdef TCG_TARGET_I32_ZERO_EXTENDED
        if (type == TCG_TYPE_I64 || op->opc == INDEX_op_qemu_cmpxchg ||
            op->opc == INDEX_op_qemu_xadd) {
            for (int i = nb_o; i < nb_o + nb_zext; i++) {
                FoldInfo *fi = &info[temp_idx(arg_temp(op->args[i]))];

                if (fi->src && fi->opc == INDEX_op_extu_i32_i64 &&
                    info[temp_idx(fi->src)].gen == fi->src_gen) {
                    op->args[i] = temp_arg(fi->src);
                }
            }
        }
#endif
#ifdef TCG_TARGET_I32_ZERO_EXTENDED
        /* These read only the low half of a register if the type is I32. */
        if (type == TCG_TYPE_I32 &&
            (op->opc == INDEX_op_addco || op->opc == INDEX_op_addcio ||
             op->opc == INDEX_op_addci || op->opc == INDEX_op_mul ||
             op->opc == INDEX_op_add || op->opc == INDEX_op_sub ||
             op->opc == INDEX_op_and || op->opc == INDEX_op_andc ||
             op->opc == INDEX_op_or || op->opc == INDEX_op_xor)) {
            for (int i = 1; i <= 2; i++) {
                FoldInfo *fi = &info[temp_idx(arg_temp(op->args[i]))];

                if (fi->src && fi->opc == INDEX_op_extrl_i64_i32 &&
                    info[temp_idx(fi->src)].gen == fi->src_gen) {
                    op->args[i] = temp_arg(fi->src);
                }
            }
        }
#endif
#ifdef TCG_TARGET_HAS_alu_sh
        if (tcg_target_alu_sh_ok(op->opc)) {
            for (int i = 2; i > 0; i--) {
                FoldInfo *fi = &info[temp_idx(arg_temp(op->args[i]))];

                if (fi->src &&
                    (fi->opc == INDEX_op_shl || fi->opc == INDEX_op_shr ||
                     fi->opc == INDEX_op_sar || fi->opc == INDEX_op_rotr) &&
                    arg_temp(op->args[i])->type == type &&
                    info[temp_idx(fi->src)].gen == fi->src_gen &&
                    arg_temp(op->args[3 - i])->kind != TEMP_CONST &&
                    tcg_target_alu_sh_shift_ok(op->opc, fi->opc)) {
                    TCGOp *n = tcg_op_insert_before(s, op, INDEX_op_alu_sh,
                                                    type, 4);
                    n->args[0] = op->args[0];
                    n->args[1] = op->args[3 - i];
                    n->args[2] = temp_arg(fi->src);
                    n->args[3] = TCG_ALU_SH(op->opc, fi->opc, fi->imm);
                    tcg_op_remove(s, op);
                    op = n;
                    def = &tcg_op_defs[op->opc];
                    break;
                }
                if (!fold_alu_sh_commutes(op->opc)) {
                    break;
                }
            }
        }
#endif
#ifdef TCG_TARGET_HAS_madd
        if (op->opc == INDEX_op_add) {
            for (int i = 1; i <= 2; i++) {
                FoldInfo *fi = &info[temp_idx(arg_temp(op->args[i]))];

                /* The product is most likely not used for anything else. */
                if (fi->src && fi->opc == INDEX_op_mul &&
                    arg_temp(op->args[i])->type == type &&
                    info[temp_idx(fi->src)].gen == fi->src_gen &&
                    info[temp_idx(fi->src2)].gen == fi->src2_gen &&
                    arg_temp(op->args[3 - i])->kind != TEMP_CONST) {
                    TCGOp *n = tcg_op_insert_before(s, op, INDEX_op_madd,
                                                    type, 4);
                    n->args[0] = op->args[0];
                    n->args[1] = temp_arg(fi->src);
                    n->args[2] = temp_arg(fi->src2);
                    n->args[3] = op->args[3 - i];
                    tcg_op_remove(s, op);
                    op = n;
                    def = &tcg_op_defs[op->opc];
                    break;
                }
            }
        }
#endif
        if (addr32 &&
            (op->opc == INDEX_op_qemu_ld || op->opc == INDEX_op_qemu_st)) {
            fold_addr32(s, op, info);
        }

        /* What is known about the output? */
        switch (op->opc) {
        case INDEX_op_extu_i32_i64:
        case INDEX_op_extrl_i64_i32:
            src = arg_temp(op->args[1]);
            src_opc = op->opc;
            break;
        case INDEX_op_mov:
            src = arg_temp(op->args[1]);
            if (src->kind != TEMP_CONST && type == TCG_TYPE_I32) {
                src_opc = INDEX_op_add;
            } else {
                src = NULL;
            }
            break;
        case INDEX_op_mul:
            src = arg_temp(op->args[1]);
            src2 = arg_temp(op->args[2]);
            src_opc = INDEX_op_mul;
            if (op->args[0] == op->args[2]) {
                src = NULL;
            }
            break;
        case INDEX_op_add:
        case INDEX_op_shl:
        case INDEX_op_shr:
        case INDEX_op_sar:
        case INDEX_op_rotr:
        case INDEX_op_rotl:
            if (arg_temp(op->args[2])->kind != TEMP_CONST ||
                (op->opc == INDEX_op_add && type != TCG_TYPE_I32)) {
                break;
            }
            src = arg_temp(op->args[1]);
            src_opc = op->opc;
            imm = arg_temp(op->args[2])->val;
            if (src_opc == INDEX_op_rotl) {
                src_opc = INDEX_op_rotr;
                imm = -imm & (tcg_type_size(type) * 8 - 1);
            }
            break;
        default:
            break;
        }
        if (src && src_opc == INDEX_op_add) {
            FoldInfo *fi = &info[temp_idx(src)];

            align = fi->align;
            if (imm) {
                align = MIN(align, ctz32(imm));
            }
            if (fi->src && fi->opc == INDEX_op_add &&
                info[temp_idx(fi->src)].gen == fi->src_gen) {
                /* Go on to where the address comes from. */
                imm = (int32_t)(imm + fi->imm);
                src = fi->src;
            }
        }

        for (int i = 0; i < nb_o; i++) {
            FoldInfo *fi = &info[temp_idx(arg_temp(op->args[i]))];
            fi->gen++;
            fi->src = NULL;
            fi->align = 0;
        }
        if (src) {
            FoldInfo *fi = &info[temp_idx(arg_temp(op->args[0]))];

            if (src != arg_temp(op->args[0])) {
                fi->src = src;
                fi->src_gen = info[temp_idx(src)].gen;
                fi->src2 = src2;
                fi->src2_gen = src2 ? info[temp_idx(src2)].gen : 0;
                fi->opc = src_opc;
                fi->imm = imm;
            }
            fi->align = align;
        }

        /* Other code may jump to a label, with other values in the temps. */
        if (op->opc == INDEX_op_set_label ||
            ((def->flags & TCG_OPF_BB_END) &&
             !(def->flags & TCG_OPF_COND_BRANCH))) {
            memset(info, 0, sizeof(FoldInfo) * s->nb_temps);
        }
    }
#endif
}

#ifdef TCG_TARGET_HAS_carry_reuse
/* Whether the host carry can stay across @op without a cost. */
static bool op_keeps_carry(TCGContext *s, const TCGOp *op)
{
    if (op->opc == INDEX_op_mul && !TCG_TARGET_MUL_KEEPS_CARRY) {
        /* This would need the slower widening multiply. */
        return false;
    }
    return tcg_target_op_keeps_carry(s, op);
}
#endif

/*
 * Guests without a carry flag get the carry of "add d, a, b" by comparing
 * d with a or b, unsigned.  Take it from the host carry instead.
 * Where the carry survives until the compare, read it there.  Otherwise
 * read it right after the add, and keep the value in a temp.
 */
static void carry_from_add_pass(TCGContext *s)
{
#ifdef TCG_TARGET_HAS_carry_reuse
    enum { MAX_DISTANCE = 24 };
    TCGOp *op;

    QTAILQ_FOREACH(op, &s->ops, link) {
        TCGOp *add = op, *next_carry = NULL;
        bool keeps_carry = true, found = false;
        TCGArg sum, part, zero;
        TCGType type;

        if (op->opc != INDEX_op_setcond) {
            continue;
        }
        if (op->args[3] == TCG_COND_LTU) {
            sum = op->args[1];
            part = op->args[2];
        } else if (op->args[3] == TCG_COND_GTU) {
            sum = op->args[2];
            part = op->args[1];
        } else {
            continue;
        }
        type = TCGOP_TYPE(op);

        for (int i = 0; i < MAX_DISTANCE; i++) {
            const TCGOpDef *def;
            bool writes_part = false, writes_sum = false;

            add = QTAILQ_PREV(add, link);
            if (!add) {
                break;
            }
            def = &tcg_op_defs[add->opc];
            if (add->opc == INDEX_op_insn_start) {
                continue;
            }
            if (add->opc == INDEX_op_call || add->opc == INDEX_op_set_label ||
                (def->flags & (TCG_OPF_BB_END | TCG_OPF_BB_EXIT |
                               TCG_OPF_COND_BRANCH))) {
                break;
            }
            for (int j = 0; j < def->nb_oargs; j++) {
                writes_sum |= add->args[j] == sum;
                writes_part |= add->args[j] == part;
            }
            if (writes_sum) {
                found = !writes_part && add->opc == INDEX_op_add &&
                        TCGOP_TYPE(add) == type &&
                        (add->args[1] == part || add->args[2] == part);
                break;
            }
            if (writes_part) {
                break;
            }
            if (def->flags & (TCG_OPF_CARRY_IN | TCG_OPF_CARRY_OUT)) {
                next_carry = add;
            }
            if (!op_keeps_carry(s, add)) {
                keeps_carry = false;
            }
        }
        /* The add must not change a carry that is used later. */
        if (!found || (next_carry && (tcg_op_defs[next_carry->opc].flags &
                                      TCG_OPF_CARRY_IN))) {
            continue;
        }

        add->opc = INDEX_op_addco;
        zero = temp_arg(tcg_constant_internal(type, 0));
        if (!keeps_carry) {
            TCGTemp *ca = tcg_temp_new_internal(type, TEMP_EBB);
            TCGOp *addci = tcg_op_insert_after(s, add, INDEX_op_addci,
                                               type, 3);

            addci->args[0] = temp_arg(ca);
            addci->args[1] = zero;
            addci->args[2] = zero;
            op->opc = INDEX_op_mov;
            op->args[1] = temp_arg(ca);
        } else {
            op->opc = INDEX_op_addci;
            op->args[1] = zero;
            op->args[2] = zero;
        }
    }
#endif
}

#ifdef TCG_TARGET_HAS_extrl_low_only
/* Whether @op, if its type is I32, reads only the low half of input @i. */
static bool op_reads_low_half(const TCGOp *op, int i)
{
    if (TCGOP_TYPE(op) != TCG_TYPE_I32) {
        return false;
    }
    switch (op->opc) {
    case INDEX_op_add:
    case INDEX_op_sub:
    case INDEX_op_mul:
    case INDEX_op_and:
    case INDEX_op_andc:
    case INDEX_op_or:
    case INDEX_op_xor:
        return true;
    case INDEX_op_st:
        return i == 0;
    case INDEX_op_qemu_st:
        return i == 0 && (get_memop(op->args[2]) & MO_SIZE) <= MO_32;
    default:
        return false;
    }
}
#endif

/*
 * With TCG_TARGET_I32_ZERO_EXTENDED, extrl_i64_i32 clears the high half of a
 * register, for uses of it as a 64-bit value or as an address.  Find those
 * that have no such use: they are only a new name for the register.
 *
 * The output of each op in op_reads_low_half() must have a clear high half
 * whatever is in that of its inputs, so this is only for hosts that say so.
 * x86-64 does not: an OR of a byte leaves the rest of the register as it is.
 *
 * Globals are written to env as 32 bits, also when a guest access faults.
 * This must come after all passes that change what reads a temp.
 */
static void extrl_low_only_pass(TCGContext *s)
{
#ifdef TCG_TARGET_HAS_extrl_low_only
    bool *high = tcg_malloc((s->nb_temps + s->nb_globals) * sizeof(bool));
    bool *next = high + s->nb_temps, again = false;
    TCGOp *op;

    /*
     * The end of a loop's iteration needs of the globals what the start of
     * the next one does.  Assume that it needs all, find out what that is
     * at the start, and do it again with that, which is still enough.
     */
    memset(next, true, s->nb_globals * sizeof(bool));
 restart:
    memset(high, false, s->nb_temps * sizeof(bool));
    QTAILQ_FOREACH_REVERSE(op, &s->ops, link) {
        const TCGOpDef *def = &tcg_op_defs[op->opc];
        int nb_oargs = def->nb_oargs, nb_iargs = def->nb_iargs;
        bool out_high = true;

        if (op->opc == INDEX_op_insn_start || op->opc == INDEX_op_discard) {
            continue;
        }
        if (op->opc == INDEX_op_call) {
            nb_oargs = TCGOP_CALLO(op);
            nb_iargs = TCGOP_CALLI(op);
        } else if (op->opc == INDEX_op_loop_back) {
            /* The next iteration gets the globals in registers. */
            memcpy(high, next, s->nb_globals * sizeof(bool));
        } else if (op->opc == INDEX_op_loop_head && !again) {
            memcpy(next, high, s->nb_globals * sizeof(bool));
            again = true;
            goto restart;
        }
        if (nb_oargs == 1 && op->args[0]) {
            out_high = high[temp_idx(arg_temp(op->args[0]))];
        }
        for (int i = 0; i < nb_oargs; i++) {
            if (op->args[i]) {
                high[temp_idx(arg_temp(op->args[i]))] = false;
            }
        }
        if (op->opc == INDEX_op_extrl_i64_i32) {
            TCGOP_FLAGS(op) = out_high ? 0 : TCGOP_EXTRL_LOW_ONLY;
        }
        if (op->fault_recipe) {
            /* The fault handler reads whole registers. */
            const TCGFaultRecipe *r = &s->fault_recipes[op->fault_recipe - 1];

            for (int i = 0; i < ARRAY_SIZE(r->xor_in) && r->xor_in[i]; i++) {
                high[temp_idx(r->xor_in[i])] = true;
            }
        }
        for (int i = 0; i < nb_iargs; i++) {
            TCGArg arg = op->args[nb_oargs + i];
            bool *h;

            if (!arg) {
                continue;
            }
            h = &high[temp_idx(arg_temp(arg))];
            if (op->opc == INDEX_op_mov && TCGOP_TYPE(op) == TCG_TYPE_I32) {
                *h |= out_high;
            } else if (!op_reads_low_half(op, i)) {
                *h = true;
            }
        }
    }
#endif
}

/*
 * Guests with 64-bit registers extend the result of 32-bit arithmetic, and
 * then often use only the low half of it.  Let such uses take the value from
 * before the extension, so that they do not wait for it.
 */
static void low_half_pass(TCGContext *s)
{
    enum { NEED_NONE, NEED_LOW, NEED_ALL };
    /* A use of input 1 only, or of inputs 1 and 2, as 32-bit values. */
    enum { LOW_1 = 1, LOW_2 = 2 };
    int nb_temps = s->nb_temps;
    uint8_t *need;
    struct {
        TCGTemp *src;
        uint32_t src_version;
        uint32_t version;
    } *info;
    uint32_t start = 1, now = 1;
    bool any = false;
    TCGOp *op;

    if (TCG_TARGET_REG_BITS != 64) {
        return;
    }
    /* Most blocks have no 32-bit arithmetic. */
    QTAILQ_FOREACH(op, &s->ops, link) {
        if ((op->opc == INDEX_op_sextract || op->opc == INDEX_op_extract) &&
            op->args[2] == 0 && op->args[3] == 32 &&
            TCGOP_TYPE(op) == TCG_TYPE_I64) {
            any = true;
            break;
        }
    }
    if (!any) {
        return;
    }
    any = false;
    need = tcg_malloc(nb_temps);
    memset(need, NEED_NONE, nb_temps);

    /* Find the temps of which only the low half is used, and the uses. */
    QTAILQ_FOREACH_REVERSE(op, &s->ops, link) {
        const TCGOpDef *def = &tcg_op_defs[op->opc];
        int nb_oargs = def->nb_oargs, nb_iargs = def->nb_iargs;
        unsigned low = 0;
        bool out_low = false;

        op->life = 0;
        if (op->opc == INDEX_op_insn_start || op->opc == INDEX_op_discard) {
            continue;
        }
        if (op->opc == INDEX_op_call) {
            nb_oargs = TCGOP_CALLO(op);
            nb_iargs = TCGOP_CALLI(op);
        } else if (nb_oargs == 1) {
            TCGTemp *ts = arg_temp(op->args[0]);

            out_low = ts->kind == TEMP_EBB && need[temp_idx(ts)] == NEED_LOW;
        }
        for (int i = 0; i < nb_oargs; i++) {
            if (op->args[i]) {
                need[temp_idx(arg_temp(op->args[i]))] = NEED_NONE;
            }
        }
        switch (op->opc) {
        case INDEX_op_extrl_i64_i32:
            low = LOW_1;
            break;
        case INDEX_op_extract:
        case INDEX_op_sextract:
            if (TCGOP_TYPE(op) == TCG_TYPE_I64 &&
                op->args[2] + op->args[3] <= 32) {
                low = LOW_1;
            }
            break;
        case INDEX_op_add:
        case INDEX_op_sub:
        case INDEX_op_mul:
        case INDEX_op_and:
        case INDEX_op_or:
        case INDEX_op_xor:
            if (TCGOP_TYPE(op) == TCG_TYPE_I64 && out_low) {
                low = LOW_1 | LOW_2;
            }
            break;
        case INDEX_op_shl:
            if (TCGOP_TYPE(op) == TCG_TYPE_I64 && out_low) {
                low = LOW_1;
            }
            break;
        default:
            break;
        }
        op->life = low;
        any |= low != 0;
        for (int i = 0; i < nb_iargs; i++) {
            TCGArg arg = op->args[nb_oargs + i];

            if (arg) {
                uint8_t *n = &need[temp_idx(arg_temp(arg))];

                *n = MAX(*n, low & (1 << i) ? NEED_LOW : NEED_ALL);
            }
        }
    }
    if (!any) {
        return;
    }

    info = tcg_malloc(sizeof(*info) * nb_temps);
    memset(info, 0, sizeof(*info) * nb_temps);
    QTAILQ_FOREACH(op, &s->ops, link) {
        const TCGOpDef *def = &tcg_op_defs[op->opc];
        TCGTemp *src = NULL;
        unsigned low = op->life;

        op->life = 0;
        if (op->opc == INDEX_op_insn_start || op->opc == INDEX_op_discard) {
            continue;
        }
        if (op->opc == INDEX_op_call || op->opc == INDEX_op_set_label ||
            (def->flags & (TCG_OPF_BB_END | TCG_OPF_COND_BRANCH))) {
            /* Forget everything. */
            start = ++now;
            continue;
        }
        for (int i = 0; i < 2; i++) {
            if (low & (1 << i)) {
                int idx = temp_idx(arg_temp(op->args[1 + i]));

                if (info[idx].src && info[idx].version >= start &&
                    info[temp_idx(info[idx].src)].version ==
                    info[idx].src_version) {
                    op->args[1 + i] = temp_arg(info[idx].src);
                }
            }
        }
        if ((op->opc == INDEX_op_extract || op->opc == INDEX_op_sextract) &&
            TCGOP_TYPE(op) == TCG_TYPE_I64 &&
            op->args[2] == 0 && op->args[3] == 32 &&
            op->args[0] != op->args[1]) {
            src = arg_temp(op->args[1]);
        }
        for (int i = 0; i < def->nb_oargs; i++) {
            int idx = temp_idx(arg_temp(op->args[i]));

            info[idx].version = ++now;
            info[idx].src = NULL;
        }
        if (src) {
            int idx = temp_idx(arg_temp(op->args[0]));

            info[idx].src = src;
            info[idx].src_version = info[temp_idx(src)].version;
        }
    }
}

/*
 * "shl t, x, b; shr d, t, c" with b <= c extracts bits from x.  Do that
 * before the shl, which may overwrite x, so that d does not wait for it.
 */
static void extract_from_shifts_pass(TCGContext *s)
{
    TCGOp *op;

    QTAILQ_FOREACH(op, &s->ops, link) {
        TCGOp *shl = op;
        TCGType type = TCGOP_TYPE(op);
        unsigned b, c, w;

        if (op->opc != INDEX_op_shr ||
            arg_temp(op->args[2])->kind != TEMP_CONST) {
            continue;
        }
        /* Not before the check: other ops may not have a type. */
        w = tcg_type_size(type) * 8;
        for (int i = 0; i < 8; i++) {
            const TCGOpDef *def;
            bool writes = false;

            shl = QTAILQ_PREV(shl, link);
            if (!shl) {
                break;
            }
            def = &tcg_op_defs[shl->opc];
            if (shl->opc == INDEX_op_insn_start) {
                continue;
            }
            if (shl->opc == INDEX_op_call || shl->opc == INDEX_op_set_label ||
                (def->flags & (TCG_OPF_BB_END | TCG_OPF_BB_EXIT |
                               TCG_OPF_COND_BRANCH))) {
                shl = NULL;
                break;
            }
            for (int j = 0; j < def->nb_oargs; j++) {
                writes |= shl->args[j] == op->args[1];
            }
            if (writes) {
                break;
            }
        }
        if (!shl || shl->opc != INDEX_op_shl || TCGOP_TYPE(shl) != type ||
            shl->args[0] != op->args[1] ||
            arg_temp(shl->args[2])->kind != TEMP_CONST) {
            continue;
        }
        b = arg_temp(shl->args[2])->val;
        c = arg_temp(op->args[2])->val;
        if (b && b <= c && c < w &&
            TCG_TARGET_extract_valid(type, c - b, w - c)) {
            TCGArg t = temp_arg(tcg_temp_new_internal(type, TEMP_EBB));
            TCGOp *ext = tcg_op_insert_before(s, shl, INDEX_op_extract,
                                              type, 4);

            ext->args[0] = t;
            ext->args[1] = shl->args[1];
            ext->args[2] = c - b;
            ext->args[3] = w - c;
            op->opc = INDEX_op_mov;
            op->args[1] = t;
        }
    }
}

/*
 * Find the op that sets @arg for use at @op, among the ops shortly before
 * it in the same extended basic block.
 */
static TCGOp *find_setter(TCGOp *op, TCGArg arg)
{
    enum { MAX_DISTANCE = 24 };

    for (int i = 0; i < MAX_DISTANCE; i++) {
        const TCGOpDef *def;

        op = QTAILQ_PREV(op, link);
        if (!op) {
            return NULL;
        }
        def = &tcg_op_defs[op->opc];
        if (op->opc == INDEX_op_insn_start) {
            continue;
        }
        if (op->opc == INDEX_op_call || op->opc == INDEX_op_set_label ||
            (def->flags & (TCG_OPF_BB_END | TCG_OPF_BB_EXIT |
                           TCG_OPF_COND_BRANCH))) {
            return NULL;
        }
        for (int j = 0; j < def->nb_oargs; j++) {
            if (op->args[j] == arg) {
                return op;
            }
        }
    }
    return NULL;
}

/* As find_setter, but look through a mov from a temp. */
static TCGOp *find_source(TCGOp *op, TCGArg arg)
{
    TCGOp *def = find_setter(op, arg);

    if (def && def->opc == INDEX_op_mov) {
        TCGOp *src = find_setter(def, def->args[1]);

        /* The temp must not change between the mov and @op. */
        if (src && find_setter(op, def->args[1]) == src) {
            return src;
        }
    }
    return def;
}

/*
 * Return true if @from comes shortly before @to in the same extended basic
 * block, and @arg has the same value as an input of both.
 */
static bool same_input(TCGOp *from, TCGOp *to, TCGArg arg)
{
    for (int i = 0; i < 64; i++) {
        const TCGOpDef *def;

        to = QTAILQ_PREV(to, link);
        if (!to) {
            return false;
        }
        def = &tcg_op_defs[to->opc];
        if (to->opc == INDEX_op_insn_start) {
            continue;
        }
        if (to->opc == INDEX_op_call || to->opc == INDEX_op_set_label ||
            (def->flags & (TCG_OPF_BB_END | TCG_OPF_BB_EXIT |
                           TCG_OPF_COND_BRANCH))) {
            return false;
        }
        for (int j = 0; j < def->nb_oargs; j++) {
            if (to->args[j] == arg) {
                return false;
            }
        }
        if (to == from) {
            return true;
        }
    }
    return false;
}

/*
 * Without a rotate insn, guests may combine the halves of a 32-bit rotate
 * with the value that the result is xored to, one after the other:
 *     shl l, x, k; sextract l, l, 0, 32; extract r, x, 32 - k, k;
 *     xor t, a, l; xor d, t, r
 * The halves have no bits in common, so this is d = a ^ sext(rotl32(x, k)).
 */
static void xor_rotate_pass(TCGContext *s)
{
    TCGOp *op;

    QTAILQ_FOREACH(op, &s->ops, link) {
        TCGOp *xor1, *sext, *shl, *ext, *new;
        TCGArg a, x, lo, rot, res, sum;
        int64_t k;
        int i;

        if (op->opc != INDEX_op_xor || TCGOP_TYPE(op) != TCG_TYPE_I64) {
            continue;
        }
        /* Either input may be the first xor, and either half may be first. */
        for (i = 1; i <= 2; i++) {
            xor1 = find_setter(op, op->args[i]);
            ext = find_source(op, op->args[3 - i]);
            if (xor1 && ext && xor1->opc == INDEX_op_xor &&
                TCGOP_TYPE(xor1) == TCG_TYPE_I64 &&
                ext->opc == INDEX_op_extract &&
                TCGOP_TYPE(ext) == TCG_TYPE_I64 &&
                ext->args[2] && ext->args[2] + ext->args[3] == 32) {
                break;
            }
        }
        if (i > 2) {
            continue;
        }
        k = ext->args[3];
        for (i = 1; i <= 2; i++) {
            sext = find_source(xor1, xor1->args[i]);
            if (!sext || sext->opc != INDEX_op_sextract ||
                TCGOP_TYPE(sext) != TCG_TYPE_I64 ||
                sext->args[2] != 0 || sext->args[3] != 32) {
                continue;
            }
            shl = find_setter(sext, sext->args[1]);
            if (shl && shl->opc == INDEX_op_shl &&
                TCGOP_TYPE(shl) == TCG_TYPE_I64 &&
                arg_temp(shl->args[2])->kind == TEMP_CONST &&
                arg_temp(shl->args[2])->val == k &&
                shl->args[1] == ext->args[1] &&
                (same_input(shl, ext, ext->args[1]) ||
                 same_input(ext, shl, ext->args[1]))) {
                break;
            }
        }
        if (i > 2) {
            continue;
        }
        a = xor1->args[3 - i];
        x = shl->args[1];
        if (a == xor1->args[i]) {
            continue;
        }

        lo = temp_arg(tcg_temp_new_internal(TCG_TYPE_I32, TEMP_EBB));
        rot = temp_arg(tcg_temp_new_internal(TCG_TYPE_I32, TEMP_EBB));
        res = temp_arg(tcg_temp_new_internal(TCG_TYPE_I64, TEMP_EBB));
        sum = temp_arg(tcg_temp_new_internal(TCG_TYPE_I64, TEMP_EBB));
        new = tcg_op_insert_before(s, shl, INDEX_op_extrl_i64_i32,
                                   TCG_TYPE_I32, 2);
        new->args[0] = lo;
        new->args[1] = x;
        if (tcg_op_supported(INDEX_op_rotl, TCG_TYPE_I32, 0)) {
            new = tcg_op_insert_before(s, shl, INDEX_op_rotl,
                                       TCG_TYPE_I32, 3);
            new->args[2] = temp_arg(tcg_constant_internal(TCG_TYPE_I32, k));
        } else {
            new = tcg_op_insert_before(s, shl, INDEX_op_rotr,
                                       TCG_TYPE_I32, 3);
            new->args[2] = temp_arg(tcg_constant_internal(TCG_TYPE_I32,
                                                          32 - k));
        }
        new->args[0] = rot;
        new->args[1] = lo;
        new = tcg_op_insert_before(s, shl, INDEX_op_ext_i32_i64,
                                   TCG_TYPE_I64, 2);
        new->args[0] = res;
        new->args[1] = rot;
        new = tcg_op_insert_before(s, xor1, INDEX_op_xor, TCG_TYPE_I64, 3);
        new->args[0] = sum;
        new->args[1] = a;
        new->args[2] = res;
        op->opc = INDEX_op_mov;
        op->args[1] = sum;
    }
}

/* If @op shifts by a constant, return the count and whether it is to the left. */
static bool const_shift(TCGOp *op, bool *left, int64_t *count)
{
    int w = tcg_type_size(TCGOP_TYPE(op)) * 8;

    switch (op->opc) {
    case INDEX_op_shl:
    case INDEX_op_shr:
        if (arg_temp(op->args[2])->kind != TEMP_CONST) {
            return false;
        }
        *left = op->opc == INDEX_op_shl;
        *count = arg_temp(op->args[2])->val;
        return true;
    case INDEX_op_extract:
        *left = false;
        *count = op->args[2];
        return op->args[2] + op->args[3] == w;
    default:
        return false;
    }
}

/*
 * Without a rotate insn, guests use two shifts in opposite directions:
 *     shl l, x, k; shr r, x, w - k; or d, l, r
 * Compute d with a rotate.  The shifts stay for as long as something can
 * see their results; if nothing can, the liveness pass removes them.
 */
static void or_rotate_pass(TCGContext *s)
{
    TCGOp *op;

    QTAILQ_FOREACH(op, &s->ops, link) {
        TCGType type;
        TCGOp *a, *b, *first, *new;
        int64_t ka, kb, k;
        bool la, lb, use_rotl;
        TCGArg x, rot;
        int w;

        if (op->opc != INDEX_op_or) {
            continue;
        }
        type = TCGOP_TYPE(op);
        w = tcg_type_size(type) * 8;
        a = find_source(op, op->args[1]);
        b = find_source(op, op->args[2]);
        if (!a || !b || a == b ||
            !const_shift(a, &la, &ka) || !const_shift(b, &lb, &kb) ||
            TCGOP_TYPE(a) != type || TCGOP_TYPE(b) != type ||
            la == lb || ka <= 0 || kb <= 0 || ka + kb != w ||
            a->args[1] != b->args[1]) {
            continue;
        }
        x = a->args[1];
        if (same_input(a, b, x)) {
            first = a;
        } else if (same_input(b, a, x)) {
            first = b;
        } else {
            continue;
        }
        k = la ? ka : kb;
        use_rotl = tcg_op_supported(INDEX_op_rotl, type, 0);
        if (!use_rotl && !tcg_op_supported(INDEX_op_rotr, type, 0)) {
            continue;
        }

        rot = temp_arg(tcg_temp_new_internal(type, TEMP_EBB));
        new = tcg_op_insert_before(s, first,
                                   use_rotl ? INDEX_op_rotl : INDEX_op_rotr,
                                   type, 3);
        new->args[0] = rot;
        new->args[1] = x;
        new->args[2] = temp_arg(tcg_constant_internal(type,
                                                      use_rotl ? k : w - k));
        op->opc = INDEX_op_mov;
        op->args[1] = rot;
    }
}

/*
 * Tell the backend which rotates have a constant count: those can write to
 * a register other than the input.  Let a 32-bit one read the low half of a
 * 64-bit value where it is, rather than a copy of it.
 */
static void rotl_imm_pass(TCGContext *s)
{
#ifdef TCG_TARGET_HAS_rotl_imm
    TCGOp *op;

    if (!TCG_TARGET_HAS_rotl_imm) {
        return;
    }
    QTAILQ_FOREACH(op, &s->ops, link) {
        TCGOp *prev;

        if ((op->opc != INDEX_op_rotl && op->opc != INDEX_op_rotr) ||
            arg_temp(op->args[2])->kind != TEMP_CONST) {
            continue;
        }
        if (op->opc == INDEX_op_rotr) {
            TCGType type = TCGOP_TYPE(op);
            int64_t n = -arg_temp(op->args[2])->val &
                        (tcg_type_size(type) * 8 - 1);

            op->opc = INDEX_op_rotl;
            op->args[2] = temp_arg(tcg_constant_internal(type, n));
        }
        TCGOP_FLAGS(op) = TCGOP_ROTL_IMM;
        prev = QTAILQ_PREV(op, link);
        if (TCGOP_TYPE(op) == TCG_TYPE_I32 && prev &&
            prev->opc == INDEX_op_extrl_i64_i32 &&
            prev->args[0] == op->args[1] &&
            arg_temp(prev->args[1])->kind != TEMP_CONST) {
            op->args[1] = prev->args[1];
        }
    }
#endif
}

/*
 * Liveness analysis: Verify the lifetime of TEMP_TB, and reduce
 * to TEMP_EBB, if possible.
 */
static void __attribute__((noinline))
liveness_pass_0(TCGContext *s)
{
    void * const multiple_ebb = (void *)(uintptr_t)-1;
    int nb_temps = s->nb_temps;
    TCGOp *op, *ebb;

    for (int i = s->nb_globals; i < nb_temps; ++i) {
        s->temps[i].state_ptr = NULL;
    }

    /*
     * Represent each EBB by the op at which it begins.  In the case of
     * the first EBB, this is the first op, otherwise it is a label.
     * Collect the uses of each TEMP_TB: NULL for unused, EBB for use
     * within a single EBB, else MULTIPLE_EBB.
     */
    ebb = QTAILQ_FIRST(&s->ops);
    QTAILQ_FOREACH(op, &s->ops, link) {
        const TCGOpDef *def;
        int nb_oargs, nb_iargs;

        switch (op->opc) {
        case INDEX_op_set_label:
            ebb = op;
            continue;
        case INDEX_op_discard:
            continue;
        case INDEX_op_call:
            nb_oargs = TCGOP_CALLO(op);
            nb_iargs = TCGOP_CALLI(op);
            break;
        default:
            def = &tcg_op_defs[op->opc];
            nb_oargs = def->nb_oargs;
            nb_iargs = def->nb_iargs;
            break;
        }

        for (int i = 0; i < nb_oargs + nb_iargs; ++i) {
            TCGTemp *ts = arg_temp(op->args[i]);

            if (ts->kind != TEMP_TB) {
                continue;
            }
            if (ts->state_ptr == NULL) {
                ts->state_ptr = ebb;
            } else if (ts->state_ptr != ebb) {
                ts->state_ptr = multiple_ebb;
            }
        }
    }

    /*
     * For TEMP_TB that turned out not to be used beyond one EBB,
     * reduce the liveness to TEMP_EBB.
     */
    for (int i = s->nb_globals; i < nb_temps; ++i) {
        TCGTemp *ts = &s->temps[i];
        if (ts->kind == TEMP_TB && ts->state_ptr != multiple_ebb) {
            ts->kind = TEMP_EBB;
        }
    }
}

static void assert_carry_dead(TCGContext *s)
{
    /*
     * Carry operations can be separated by a few insns like mov,
     * load or store, but they should always be "close", and
     * carry-out operations should always be paired with carry-in.
     * At various boundaries, carry must have been consumed.
     */
    tcg_debug_assert(!s->carry_live);
}

/* As above, for places that reuse_carry_pass can extend the carry across. */
static void assert_carry_dead_or_reused(TCGContext *s)
{
#ifndef TCG_TARGET_HAS_carry_reuse
    assert_carry_dead(s);
#endif
}

/*
 * Turn "ld a, addr; ld b, addr + 8; pair_vec v, b, a" into one load, if
 * @op, the pair_vec, is the last use of both.  Liveness then has seen
 * everything after @op, and the caller goes on with the op before it.
 */
static bool fuse_pair_ld(TCGContext *s, TCGOp *op)
{
#ifdef TCG_TARGET_HAS_qemu_ld_to_vec
    TCGOp *hi = QTAILQ_PREV(op, link), *lo;
    TCGArg oi;

    /* The second load has the first half of the vector. */
    if (hi->opc != INDEX_op_qemu_ld ||
        !(TCGOP_FLAGS(hi) & TCGOP_QEMU_LD_TO_VEC) ||
        hi->args[0] != op->args[1] ||
        !(arg_temp(op->args[1])->state & TS_DEAD) ||
        !(arg_temp(op->args[2])->state & TS_DEAD)) {
        return false;
    }
    lo = QTAILQ_PREV(hi, link);
    if (lo && lo->opc == INDEX_op_add) {
        /* The address of the second load, before the 8 was folded. */
        if (lo->args[0] == hi->args[1]) {
            return false;
        }
        lo = QTAILQ_PREV(lo, link);
    }
    if (!lo || lo->opc != INDEX_op_qemu_ld ||
        !(TCGOP_FLAGS(lo) & TCGOP_QEMU_LD_TO_VEC) ||
        lo->args[0] != op->args[2] || lo->args[0] == hi->args[0] ||
        lo->args[1] != hi->args[1]) {
        return false;
    }
    if (lo->fault_recipe || hi->fault_recipe) {
        return false;
    }
    oi = lo->args[2];
    if ((uint32_t)oi != (uint32_t)hi->args[2] ||
        sextract64(oi, 32, 32) + 8 != sextract64(hi->args[2], 32, 32) ||
        !tcg_target_qemu_ld_swapped_pair(s, get_memop(oi))) {
        return false;
    }

    op->opc = INDEX_op_qemu_ld;
    op->args[1] = lo->args[1];
    op->args[2] = oi;
    TCGOP_FLAGS(op) = TCGOP_QEMU_LD_TO_VEC;
    tcg_op_remove(s, lo);
    tcg_op_remove(s, hi);
    return true;
#else
    return false;
#endif
}

/* For a guest access that has a TCGFaultRecipe, after la_global_live. */
static void la_fault_recipe(TCGContext *s, const TCGOp *op)
{
#if defined(TCG_TARGET_HAS_INLINE_QEMU_LDST) && \
    defined(TCG_TARGET_HAS_carry_reuse)
    TCGFaultRecipe *r;

    if (!op->fault_recipe) {
        return;
    }
    r = &s->fault_recipes[op->fault_recipe - 1];
    /* These are overwritten before anything else needs them. */
    if (r->carry) {
        r->carry->state = TS_DEAD;
        r->carry_dies = !s->carry_live;
        s->carry_live = true;
    }
    if (r->xor_out) {
        r->xor_out->state = TS_DEAD;
        for (int i = 0; i < ARRAY_SIZE(r->xor_in); i++) {
            TCGTemp *ts = r->xor_in[i];

            /* Globals are live already, or in env. */
            if (ts && ts->kind == TEMP_EBB && (ts->state & TS_DEAD)) {
                ts->state &= ~TS_DEAD;
                *la_temp_pref(ts) = tcg_target_available_regs[ts->type];
            }
        }
    }
#endif
}

/* Liveness analysis : update the opc_arg_life array to tell if a
   given input arguments is dead. Instructions updating dead
   temporaries are removed. */
static void __attribute__((noinline))
liveness_pass_1(TCGContext *s)
{
    int nb_globals = s->nb_globals;
    int nb_temps = s->nb_temps;
    TCGOp *op, *op_prev;
    TCGRegSet *prefs;

    s->has_addci = false;
    s->has_extrl = false;
    prefs = tcg_malloc(sizeof(TCGRegSet) * nb_temps);
    for (int i = 0; i < nb_temps; ++i) {
        s->temps[i].state_ptr = prefs + i;
    }

    /* ??? Should be redundant with the exit_tb that ends the TB.  */
    la_func_end(s, nb_globals, nb_temps);

    s->carry_live = false;
    QTAILQ_FOREACH_REVERSE_SAFE(op, &s->ops, link, op_prev) {
        int nb_iargs, nb_oargs;
        TCGOpcode opc_new, opc_new2;
        TCGLifeData arg_life = 0;
        TCGTemp *ts;
        TCGOpcode opc = op->opc;
        const TCGOpDef *def;
        const TCGArgConstraint *args_ct;

        switch (opc) {
        case INDEX_op_call:
            assert_carry_dead(s);
            {
                const TCGHelperInfo *info = tcg_call_info(op);
                int call_flags = tcg_call_flags(op);

                nb_oargs = TCGOP_CALLO(op);
                nb_iargs = TCGOP_CALLI(op);

                /* pure functions can be removed if their result is unused */
                if (call_flags & TCG_CALL_NO_SIDE_EFFECTS) {
                    for (int i = 0; i < nb_oargs; i++) {
                        ts = arg_temp(op->args[i]);
                        if (ts->state != TS_DEAD) {
                            goto do_not_remove_call;
                        }
                    }
                    goto do_remove;
                }
            do_not_remove_call:

                /* Output args are dead.  */
                for (int i = 0; i < nb_oargs; i++) {
                    ts = arg_temp(op->args[i]);
                    if (ts->state & TS_DEAD) {
                        arg_life |= DEAD_ARG << i;
                    }
                    if (ts->state & TS_MEM) {
                        arg_life |= SYNC_ARG << i;
                    }
                    ts->state = TS_DEAD;
                    la_reset_pref(ts);
                }

                /* Not used -- it will be tcg_target_call_oarg_reg().  */
                memset(op->output_pref, 0, sizeof(op->output_pref));

                if (!(call_flags & (TCG_CALL_NO_WRITE_GLOBALS |
                                    TCG_CALL_NO_READ_GLOBALS))) {
                    la_global_kill(s, nb_globals);
                } else if (!(call_flags & TCG_CALL_NO_READ_GLOBALS)) {
                    la_global_sync(s, nb_globals);
                }

                /* Record arguments that die in this helper.  */
                for (int i = nb_oargs; i < nb_iargs + nb_oargs; i++) {
                    ts = arg_temp(op->args[i]);
                    if (ts->state & TS_DEAD) {
                        arg_life |= DEAD_ARG << i;
                    }
                }

                /* For all live registers, remove call-clobbered prefs.  */
                la_cross_call(s, nb_temps);

                /*
                 * Input arguments are live for preceding opcodes.
                 *
                 * For those arguments that die, and will be allocated in
                 * registers, clear the register set for that arg, to be
                 * filled in below.  For args that will be on the stack,
                 * reset to any available reg.  Process arguments in reverse
                 * order so that if a temp is used more than once, the stack
                 * reset to max happens before the register reset to 0.
                 */
                for (int i = nb_iargs - 1; i >= 0; i--) {
                    const TCGCallArgumentLoc *loc = &info->in[i];
                    ts = arg_temp(op->args[nb_oargs + i]);

                    if (ts->state & TS_DEAD) {
                        switch (loc->kind) {
                        case TCG_CALL_ARG_NORMAL:
                        case TCG_CALL_ARG_EXTEND_U:
                        case TCG_CALL_ARG_EXTEND_S:
                            if (arg_slot_reg_p(loc->arg_slot)) {
                                *la_temp_pref(ts) = 0;
                                break;
                            }
                            /* fall through */
                        default:
                            *la_temp_pref(ts) =
                                tcg_target_available_regs[ts->type];
                            break;
                        }
                        ts->state &= ~TS_DEAD;
                    }
                }

                /*
                 * For each input argument, add its input register to prefs.
                 * If a temp is used once, this produces a single set bit;
                 * if a temp is used multiple times, this produces a set.
                 */
                for (int i = 0; i < nb_iargs; i++) {
                    const TCGCallArgumentLoc *loc = &info->in[i];
                    ts = arg_temp(op->args[nb_oargs + i]);

                    switch (loc->kind) {
                    case TCG_CALL_ARG_NORMAL:
                    case TCG_CALL_ARG_EXTEND_U:
                    case TCG_CALL_ARG_EXTEND_S:
                        if (arg_slot_reg_p(loc->arg_slot)) {
                            tcg_regset_set_reg(*la_temp_pref(ts),
                                tcg_target_call_iarg_regs[loc->arg_slot]);
                        }
                        break;
                    default:
                        break;
                    }
                }
            }
            break;
        case INDEX_op_insn_start:
            assert_carry_dead_or_reused(s);
            break;
        case INDEX_op_pair_vec:
            if (arg_temp(op->args[0])->state != TS_DEAD &&
                fuse_pair_ld(s, op)) {
                opc = op->opc;
                op_prev = QTAILQ_PREV(op, link);
                goto do_not_remove;
            }
            goto do_default;
        case INDEX_op_discard:
            /* mark the temporary as dead */
            ts = arg_temp(op->args[0]);
            ts->state = TS_DEAD;
            la_reset_pref(ts);
            break;

        case INDEX_op_muls2:
            opc_new = INDEX_op_mul;
            opc_new2 = INDEX_op_mulsh;
            goto do_mul2;
        case INDEX_op_mulu2:
            opc_new = INDEX_op_mul;
            opc_new2 = INDEX_op_muluh;
        do_mul2:
            if (s->carry_live) {
                /* See reuse_carry_pass: mul would change the carry. */
                assert_carry_dead_or_reused(s);
                goto do_default;
            }
            if (arg_temp(op->args[1])->state == TS_DEAD) {
                if (arg_temp(op->args[0])->state == TS_DEAD) {
                    /* Both parts of the operation are dead.  */
                    goto do_remove;
                }
                /* The high part of the operation is dead; generate the low. */
                op->opc = opc = opc_new;
                op->args[1] = op->args[2];
                op->args[2] = op->args[3];
            } else if (arg_temp(op->args[0])->state == TS_DEAD &&
                       tcg_op_supported(opc_new2, TCGOP_TYPE(op), 0)) {
                /* The low part of the operation is dead; generate the high. */
                op->opc = opc = opc_new2;
                op->args[0] = op->args[1];
                op->args[1] = op->args[2];
                op->args[2] = op->args[3];
            } else {
                goto do_not_remove;
            }
            /* Mark the single-word operation live.  */
            goto do_not_remove;

        case INDEX_op_addco:
            if (s->carry_live) {
                goto do_not_remove;
            }
            op->opc = opc = INDEX_op_add;
            goto do_default;

        case INDEX_op_addcio:
            if (s->carry_live) {
                goto do_not_remove;
            }
            op->opc = opc = INDEX_op_addci;
            goto do_default;

        case INDEX_op_subbo:
            if (s->carry_live) {
                goto do_not_remove;
            }
            /* Lower to sub, but this may also require canonicalization. */
            op->opc = opc = INDEX_op_sub;
            ts = arg_temp(op->args[2]);
            if (ts->kind == TEMP_CONST) {
                ts = tcg_constant_internal(ts->type, -ts->val);
                if (ts->state_ptr == NULL) {
                    tcg_debug_assert(temp_idx(ts) == nb_temps);
                    nb_temps++;
                    ts->state_ptr = tcg_malloc(sizeof(TCGRegSet));
                    ts->state = TS_DEAD;
                    la_reset_pref(ts);
                }
                op->args[2] = temp_arg(ts);
                op->opc = opc = INDEX_op_add;
            }
            goto do_default;

        case INDEX_op_subbio:
            if (s->carry_live) {
                goto do_not_remove;
            }
            op->opc = opc = INDEX_op_subbi;
            goto do_default;

        case INDEX_op_addc1o:
            if (s->carry_live) {
                goto do_not_remove;
            }
            /* Lower to add, add +1. */
            op_prev = tcg_op_insert_before(s, op, INDEX_op_add,
                                           TCGOP_TYPE(op), 3);
            op_prev->args[0] = op->args[0];
            op_prev->args[1] = op->args[1];
            op_prev->args[2] = op->args[2];
            op->opc = opc = INDEX_op_add;
            op->args[1] = op->args[0];
            ts = arg_temp(op->args[0]);
            ts = tcg_constant_internal(ts->type, 1);
            op->args[2] = temp_arg(ts);
            goto do_default;

        case INDEX_op_subb1o:
            if (s->carry_live) {
                goto do_not_remove;
            }
            /* Lower to sub, add -1. */
            op_prev = tcg_op_insert_before(s, op, INDEX_op_sub,
                                           TCGOP_TYPE(op), 3);
            op_prev->args[0] = op->args[0];
            op_prev->args[1] = op->args[1];
            op_prev->args[2] = op->args[2];
            op->opc = opc = INDEX_op_add;
            op->args[1] = op->args[0];
            ts = arg_temp(op->args[0]);
            ts = tcg_constant_internal(ts->type, -1);
            op->args[2] = temp_arg(ts);
            goto do_default;

        default:
        do_default:
            /*
             * Test if the operation can be removed because all
             * its outputs are dead. We assume that nb_oargs == 0
             * implies side effects.
             */
            def = &tcg_op_defs[opc];
            if (!(def->flags & TCG_OPF_SIDE_EFFECTS) && def->nb_oargs != 0) {
                for (int i = def->nb_oargs - 1; i >= 0; i--) {
                    if (arg_temp(op->args[i])->state != TS_DEAD) {
                        goto do_not_remove;
                    }
                }
                goto do_remove;
            }
            goto do_not_remove;

        do_remove:
            tcg_op_remove(s, op);
            break;

        do_not_remove:
            def = &tcg_op_defs[opc];
            nb_iargs = def->nb_iargs;
            nb_oargs = def->nb_oargs;

            for (int i = 0; i < nb_oargs; i++) {
                ts = arg_temp(op->args[i]);

                /* Remember the preference of the uses that followed.  */
                if (i < ARRAY_SIZE(op->output_pref)) {
                    op->output_pref[i] = *la_temp_pref(ts);
                }

                /* Output args are dead.  */
                if (ts->state & TS_DEAD) {
                    arg_life |= DEAD_ARG << i;
                }
                if (ts->state & TS_MEM) {
                    arg_life |= SYNC_ARG << i;
                }
                ts->state = TS_DEAD;
                la_reset_pref(ts);
            }

            /* If end of basic block, update.  */
            if (def->flags & TCG_OPF_BB_EXIT) {
                assert_carry_dead(s);
                la_func_end(s, nb_globals, nb_temps);
            } else if (def->flags & TCG_OPF_COND_BRANCH) {
                assert_carry_dead(s);
                if (op_is_loop_exit(op)) {
                    la_loop_exit(s, nb_globals, nb_temps);
                } else {
                    la_bb_sync(s, nb_globals, nb_temps);
                }
            } else if (def->flags & TCG_OPF_BB_END) {
                assert_carry_dead(s);
                la_bb_end(s, nb_globals, nb_temps);
                if (opc == INDEX_op_loop_back) {
                    la_loop_back(s);
                }
            } else if (def->flags & TCG_OPF_SIDE_EFFECTS) {
                assert_carry_dead_or_reused(s);
                if (op_lazy_globals(s, op, def)) {
                    la_global_live(s, nb_globals);
                    la_fault_recipe(s, op);
                } else {
                    la_global_sync(s, nb_globals);
                }
                if (op_call_clobber(s, op, def)) {
                    la_cross_call(s, nb_temps);
                }
            }

            /* Record arguments that die in this opcode.  */
            for (int i = nb_oargs; i < nb_oargs + nb_iargs; i++) {
                ts = arg_temp(op->args[i]);
                if (ts->state & TS_DEAD) {
                    arg_life |= DEAD_ARG << i;
                }
            }
            if (def->flags & TCG_OPF_CARRY_OUT) {
                s->carry_live = false;
            }
            if (opc == INDEX_op_extrl_i64_i32) {
                s->has_extrl = true;
            }
            if (opc == INDEX_op_addci) {
                s->has_addci = true;
                /* With reuse_carry_pass, a later op may want the same carry. */
                TCGOP_FLAGS(op) = s->carry_live ? TCGOP_ADDCI_KEEPS_CARRY : 0;
                tcg_debug_assert(!s->carry_live ||
                                 TCG_TARGET_ADDCI_KEEPS_CARRY ||
                                 (arg_temp(op->args[1])->kind == TEMP_CONST &&
                                  arg_temp(op->args[1])->val == 0 &&
                                  arg_temp(op->args[2])->kind == TEMP_CONST &&
                                  arg_temp(op->args[2])->val == 0));
            }

            /* Input arguments are live for preceding opcodes.  */
            for (int i = nb_oargs; i < nb_oargs + nb_iargs; i++) {
                ts = arg_temp(op->args[i]);
                if (ts->state & TS_DEAD) {
                    /* For operands that were dead, initially allow
                       all regs for the type.  */
                    *la_temp_pref(ts) = tcg_target_available_regs[ts->type];
                    ts->state &= ~TS_DEAD;
                }
            }
            if (def->flags & TCG_OPF_CARRY_IN) {
                s->carry_live = true;
            }

            /* Incorporate constraints for this operand.  */
            switch (opc) {
            case INDEX_op_mov:
                /* Note that these are TCG_OPF_NOT_PRESENT and do not
                   have proper constraints.  That said, special case
                   moves to propagate preferences backward.  */
                if (IS_DEAD_ARG(1)) {
                    *la_temp_pref(arg_temp(op->args[0]))
                        = *la_temp_pref(arg_temp(op->args[1]));
                }
                break;

            default:
                args_ct = opcode_args_ct(op);
                for (int i = nb_oargs; i < nb_oargs + nb_iargs; i++) {
                    const TCGArgConstraint *ct = &args_ct[i];
                    TCGRegSet set, *pset;

                    ts = arg_temp(op->args[i]);
                    pset = la_temp_pref(ts);
                    set = *pset;

                    set &= ct->regs;
                    if (ct->ialias) {
                        set &= output_pref(op, ct->alias_index);
                    }
                    /* If the combination is not possible, restart.  */
                    if (set == 0) {
                        set = ct->regs;
                    }
                    *pset = set;
                }
                break;
            }
            break;
        }
        op->life = arg_life;
    }
    assert_carry_dead(s);
}

/*
 * Guests compute the two halves of a product with two insns, in multi-word
 * multiplication often with several others in between.  Let the first one
 * compute both halves, and keep the second half in a temp until the other.
 * Do so at any distance: a whole row of products may be in between, and even
 * a store and a load of the temp are better than another multiplication.
 * This needs the results of liveness_pass_1, which must run again if it
 * returns true, and comes before reuse_carry_pass, as that knows mulu2.
 */
static bool mul_pair_pass(TCGContext *s)
{
    enum { NB_PRODUCTS = 16, NB_TEMPS = 32 };
    struct {
        TCGOp *op;              /* NULL if the entry is free */
        TCGTemp *a, *b;
        bool high;
        int pos;
    } prod[NB_PRODUCTS];
    struct {
        TCGTemp *ts;
        int end;
    } pool[NB_TEMPS];
    const TCGType type = TCG_TYPE_I64;
    /* Entries in use, which are often none: most code does not multiply. */
    int nb_prod = 0, nb_pool = 0;
    unsigned next = 0;
    int pos = 0;
    bool changes = false;
    TCGOp *op;

    if (TCG_TARGET_REG_BITS != 64 ||
        !tcg_op_supported(INDEX_op_mulu2, type, 0)) {
        return false;
    }
    QTAILQ_FOREACH(op, &s->ops, link) {
        const TCGOpDef *def = &tcg_op_defs[op->opc];
        TCGTemp *a, *b;
        bool high = true;
        int i, t;

        if (op->opc == INDEX_op_insn_start) {
            continue;
        }
        pos++;
        if (op->opc == INDEX_op_call || (def->flags & TCG_OPF_BB_END)) {
            /* Calls may write to globals; temps do not outlive a block. */
            nb_prod = next = 0;
            continue;
        }

        switch (op->opc) {
        case INDEX_op_mul:
            high = false;
            break;
        case INDEX_op_muluh:
            break;
        case INDEX_op_mulu2:
            /* A dead low half may still have to be saved to env. */
            if ((op->life & (DEAD_ARG << 0)) && !(op->life & (SYNC_ARG << 0))) {
                break;
            }
            /* fall through */
        default:
            goto written;
        }
        if (TCGOP_TYPE(op) != type) {
            goto written;
        }
        a = arg_temp(op->args[def->nb_oargs]);
        b = arg_temp(op->args[def->nb_oargs + 1]);

        for (i = 0; i < nb_prod; i++) {
            if (prod[i].op && prod[i].high != high &&
                ((prod[i].a == a && prod[i].b == b) ||
                 (prod[i].a == b && prod[i].b == a))) {
                break;
            }
        }
        t = NB_TEMPS;
        if (i < nb_prod) {
            /* A temp that is not in use since the first insn. */
            for (t = 0; t < nb_pool; t++) {
                if (pool[t].end <= prod[i].pos) {
                    break;
                }
            }
        }
        if (t < NB_TEMPS) {
            TCGOp *first = prod[i].op;
            TCGArg out = first->args[first->opc == INDEX_op_mulu2];
            TCGArg res = op->args[op->opc == INDEX_op_mulu2];
            TCGArg tmp;

            if (t == nb_pool) {
                pool[nb_pool++].ts = tcg_temp_new_internal(type, TEMP_EBB);
            }
            pool[t].end = pos;
            tmp = temp_arg(pool[t].ts);

            first->opc = INDEX_op_mulu2;
            first->args[high] = tmp;
            first->args[!high] = out;
            first->args[2] = temp_arg(prod[i].a);
            first->args[3] = temp_arg(prod[i].b);
            first->life = 0;
            TCGOP_FLAGS(first) = 0;

            op->opc = INDEX_op_mov;
            op->args[0] = res;
            op->args[1] = tmp;
            op->life = 0;
            TCGOP_FLAGS(op) = 0;
            def = &tcg_op_defs[INDEX_op_mov];
            prod[i].op = NULL;
            changes = true;
        } else {
            i = next++ % NB_PRODUCTS;
            nb_prod = MAX(nb_prod, i + 1);
            prod[i].op = op;
            prod[i].a = a;
            prod[i].b = b;
            prod[i].high = high;
            prod[i].pos = pos;
        }

 written:
        if (!nb_prod) {
            continue;
        }
        for (int o = 0; o < def->nb_oargs; o++) {
            TCGTemp *ts = arg_temp(op->args[o]);

            for (i = 0; i < nb_prod; i++) {
                if (prod[i].a == ts || prod[i].b == ts) {
                    prod[i].op = NULL;
                }
            }
        }
    }
    return changes;
}

/*
 * A guest carry flag is made by "addci ca, 0, 0" and turned back into a
 * carry by "addco unused, ca, -1".  If nothing in between changes the host
 * carry, that still has the value of @ca, and the addco can go.
 * This runs after liveness_pass_1 has removed the ops that are not needed,
 * and liveness must run again if it returns true.
 */
static bool reuse_carry_pass(TCGContext *s)
{
    bool changes = false;
#ifdef TCG_TARGET_HAS_carry_reuse
    TCGTemp *ca = NULL;
    TCGOp *start = NULL, *op, *next;

    QTAILQ_FOREACH_SAFE(op, &s->ops, link, next) {
        const TCGOpDef *def = &tcg_op_defs[op->opc];
        TCGLifeData arg_life = op->life;

        if (op->opc == INDEX_op_insn_start || op->opc == INDEX_op_discard) {
            continue;
        }
        if (op->opc == INDEX_op_addci) {
            TCGTemp *z1 = arg_temp(op->args[1]);
            TCGTemp *z2 = arg_temp(op->args[2]);

            ca = NULL;
            if (z1->kind == TEMP_CONST && z1->val == 0 &&
                z2->kind == TEMP_CONST && z2->val == 0) {
                ca = arg_temp(op->args[0]);
                start = op;
            }
            continue;
        }
        if (!ca) {
            continue;
        }
        if (op->opc == INDEX_op_addco &&
            arg_temp(op->args[1]) == ca &&
            IS_DEAD_ARG(0) && !NEED_SYNC_ARG(0)) {
            TCGTemp *m1 = arg_temp(op->args[2]);

            if (m1->kind == TEMP_CONST &&
                (TCGOP_TYPE(op) == TCG_TYPE_I32
                 ? (int32_t)m1->val == -1 : m1->val == -1)) {
                /* Only the widening multiply leaves the carry alone. */
                while ((start = QTAILQ_NEXT(start, link)) != op) {
                    if (start->opc == INDEX_op_mul &&
                        !TCG_TARGET_MUL_KEEPS_CARRY) {
                        TCGType type = TCGOP_TYPE(start);
                        TCGTemp *hi = tcg_temp_new_internal(type, TEMP_EBB);
                        TCGOp *mul2 = tcg_op_insert_after(s, start,
                                                          INDEX_op_mulu2,
                                                          type, 4);

                        mul2->args[0] = start->args[0];
                        mul2->args[1] = temp_arg(hi);
                        mul2->args[2] = start->args[1];
                        mul2->args[3] = start->args[2];
                        tcg_temp_free_internal(hi);
                        tcg_op_remove(s, start);
                        start = mul2;
                    }
                }
                tcg_op_remove(s, op);
                changes = true;
            }
            ca = NULL;
            continue;
        }
        if (!tcg_target_op_keeps_carry(s, op)) {
            ca = NULL;
            continue;
        }
        for (int i = 0; i < def->nb_oargs; i++) {
            if (arg_temp(op->args[i]) == ca) {
                ca = NULL;
                break;
            }
        }
    }
#endif
    return changes;
}

#ifdef TCG_TARGET_HAS_carry_reuse
/* Return true if the host carry from before @op is used after it. */
static bool carry_used_after(TCGOp *op)
{
    while ((op = QTAILQ_NEXT(op, link)) != NULL) {
        unsigned flags = tcg_op_defs[op->opc].flags;

        if (flags & TCG_OPF_CARRY_IN) {
            return true;
        }
        if (op->opc == INDEX_op_call ||
            (flags & (TCG_OPF_CARRY_OUT | TCG_OPF_BB_END | TCG_OPF_BB_EXIT))) {
            return false;
        }
    }
    return false;
}

/*
 * @op is "addci ca, 0, 0" where ca is a temp, which is used only by
 * "mov d, ca; add d, d, x" after the host carry is gone.  If x has its value
 * at @op already, add the carry to it there.
 */
static bool add_carry_early(TCGContext *s, TCGOp *op)
{
#ifdef TCG_TARGET_HAS_carry_reuse
    TCGArg ca = op->args[0];
    TCGOp *mov = NULL, *add, *q;

    if (arg_temp(ca)->kind != TEMP_EBB) {
        return false;
    }
    for (q = QTAILQ_NEXT(op, link); q; q = QTAILQ_NEXT(q, link)) {
        const TCGOpDef *def = &tcg_op_defs[q->opc];

        if (q->opc == INDEX_op_insn_start) {
            continue;
        }
        if (q->opc == INDEX_op_call || q->opc == INDEX_op_discard ||
            (def->flags & (TCG_OPF_BB_END | TCG_OPF_BB_EXIT |
                           TCG_OPF_COND_BRANCH))) {
            return false;
        }
        for (int i = 0; i < def->nb_oargs + def->nb_iargs; i++) {
            if (q->args[i] == ca) {
                mov = q;
            }
        }
        if (mov) {
            break;
        }
    }
    /* The mov must be the last use of ca. */
    if (!mov || mov->opc != INDEX_op_mov ||
        !(mov->life & (DEAD_ARG << 1)) || mov->args[0] == ca) {
        return false;
    }
    add = mov;
    do {
        add = QTAILQ_NEXT(add, link);
    } while (add && add->opc == INDEX_op_insn_start);
    if (!add || add->opc != INDEX_op_add || TCGOP_TYPE(add) != TCG_TYPE_I64 ||
        add->args[0] != mov->args[0]) {
        return false;
    }
    /* With an input other than 0, the addci changes the host carry. */
    if (carry_used_after(op)) {
        return false;
    }
    for (int i = 1; i <= 2; i++) {
        TCGArg x = add->args[3 - i];

        if (add->args[i] != mov->args[0] || x == mov->args[0] ||
            arg_temp(x)->kind == TEMP_CONST) {
            continue;
        }
        for (q = add; q != op; q = QTAILQ_PREV(q, link)) {
            if (q != add && q->opc != INDEX_op_insn_start) {
                for (int j = 0; j < tcg_op_defs[q->opc].nb_oargs; j++) {
                    if (q->args[j] == x) {
                        return false;
                    }
                }
            }
        }
        op->args[1] = x;
        add->opc = INDEX_op_mov;
        add->args[1] = ca;
        TCGOP_FLAGS(add) = 0;
        tcg_op_remove(s, mov);
        return true;
    }
#endif
    return false;
}
#endif

/*
 * "addci ca, 0, 0" gives a carry as a value, and "add d, x, ca" adds it to
 * the next word.  If nothing in between changes the host carry, add that
 * itself, so that d does not wait for ca.  Often nothing else needs ca then.
 */
static bool add_carry_pass(TCGContext *s)
{
    bool changes = false;
#ifdef TCG_TARGET_HAS_carry_reuse
    TCGOp *op;

    QTAILQ_FOREACH(op, &s->ops, link) {
        TCGOp *add = op;
        TCGType type;
        TCGArg ca;

        if (op->opc != INDEX_op_addci ||
            arg_temp(op->args[1])->kind != TEMP_CONST ||
            arg_temp(op->args[1])->val != 0 ||
            op->args[1] != op->args[2]) {
            continue;
        }
        if (add_carry_early(s, op)) {
            changes = true;
            continue;
        }
        type = TCGOP_TYPE(op);
        ca = op->args[0];
        while ((add = QTAILQ_NEXT(add, link)) != NULL) {
            const TCGOpDef *def = &tcg_op_defs[add->opc];
            bool writes = false;

            if (add->opc == INDEX_op_insn_start ||
                add->opc == INDEX_op_discard) {
                continue;
            }
            if (add->opc == INDEX_op_add && TCGOP_TYPE(add) == type &&
                (add->args[1] == ca) != (add->args[2] == ca)) {
                int i = add->args[1] == ca ? 2 : 1;
                TCGArg x = add->args[i], y = op->args[1];
                TCGOp *prev = QTAILQ_PREV(add, link);

                if (arg_temp(x)->kind != TEMP_CONST &&
                    (TCG_TARGET_ADDCI_KEEPS_CARRY ||
                     !carry_used_after(add))) {
                    /* Often this is "add x, a, b; add d, x, ca". */
                    if (prev->opc == INDEX_op_add &&
                        TCGOP_TYPE(prev) == type && prev->args[0] == x &&
                        arg_temp(x)->kind == TEMP_EBB &&
                        (add->args[0] == x ||
                         (add->life & (DEAD_ARG << i))) &&
                        prev->args[1] != ca && prev->args[2] != ca &&
                        arg_temp(prev->args[1])->kind != TEMP_CONST &&
                        arg_temp(prev->args[2])->kind != TEMP_CONST) {
                        x = prev->args[1];
                        y = prev->args[2];
                        tcg_op_remove(s, prev);
                    }
                    add->opc = INDEX_op_addci;
                    add->args[1] = x;
                    add->args[2] = y;
                    TCGOP_FLAGS(add) = 0;
                    changes = true;
                }
                break;
            }
            if (!op_keeps_carry(s, add)) {
                break;
            }
            for (int i = 0; i < def->nb_oargs; i++) {
                writes |= add->args[i] == ca;
            }
            if (writes) {
                break;
            }
        }
    }
#endif
    return changes;
}

#if defined(TCG_TARGET_HAS_INLINE_QEMU_LDST) && \
    defined(TCG_TARGET_HAS_carry_reuse)
#define MAX_FAULT_RECIPES  TCG_MAX_INSNS
#define MAX_RECIPE_USES    16

static TCGFaultRecipe *op_fault_recipe(TCGContext *s, const TCGOp *op)
{
    return op->fault_recipe ? &s->fault_recipes[op->fault_recipe - 1] : NULL;
}

static TCGFaultRecipe *get_fault_recipe(TCGContext *s, TCGOp *op)
{
    if (!op->fault_recipe) {
        if (!s->fault_recipes) {
            s->fault_recipes = tcg_malloc(sizeof(TCGFaultRecipe) *
                                          MAX_FAULT_RECIPES);
        }
        s->fault_recipes[s->nb_fault_recipes++] = (TCGFaultRecipe) { };
        op->fault_recipe = s->nb_fault_recipes;
    }
    return op_fault_recipe(s, op);
}

/*
 * What @op means for a global @g that was set before it and that we would
 * like to compute at a fault only.
 */
typedef enum { G_PASS, G_FAULT, G_DONE, G_NEEDED } GlobalUse;

static GlobalUse op_global_use(TCGContext *s, const TCGOp *op, TCGTemp *g)
{
    const TCGOpDef *def = &tcg_op_defs[op->opc];

    switch (op->opc) {
    case INDEX_op_insn_start:
    case INDEX_op_discard:
        return G_PASS;
    case INDEX_op_call:
    case INDEX_op_mb:
    case INDEX_op_plugin_cb:
    case INDEX_op_plugin_mem_cb:
        return G_NEEDED;
    default:
        break;
    }
    if (def->flags & (TCG_OPF_BB_END | TCG_OPF_BB_EXIT |
                      TCG_OPF_COND_BRANCH)) {
        return G_NEEDED;
    }
    for (int i = def->nb_oargs; i < def->nb_oargs + def->nb_iargs; i++) {
        if (arg_temp(op->args[i]) == g) {
            return G_NEEDED;
        }
    }
    if (def->flags & TCG_OPF_SIDE_EFFECTS) {
        for (int i = 0; i < def->nb_oargs; i++) {
            if (arg_temp(op->args[i]) == g) {
                return G_NEEDED;
            }
        }
        return op_lazy_globals(s, op, def) ? G_FAULT : G_NEEDED;
    }
    for (int i = 0; i < def->nb_oargs; i++) {
        if (arg_temp(op->args[i]) == g) {
            return G_DONE;
        }
    }
    return G_PASS;
}

static bool op_writes_temp(const TCGOp *op, const TCGTemp *ts)
{
    if (op->opc != INDEX_op_insn_start && op->opc != INDEX_op_discard) {
        for (int i = 0; i < tcg_op_defs[op->opc].nb_oargs; i++) {
            if (arg_temp(op->args[i]) == ts) {
                return true;
            }
        }
    }
    return false;
}

/*
 * Delete @op, but not the end that it puts to the life of the previous value
 * of its output: that may be in a register, and must not get to env.
 */
static void discard_instead(TCGContext *s, TCGOp *op)
{
    TCGOp *new_op = tcg_op_insert_before(s, op, INDEX_op_discard,
                                         TCGOP_TYPE(op), 1);

    new_op->args[0] = op->args[0];
    tcg_op_remove(s, op);
}

/* @op is "addci g, 0, 0": use the host carry at faults, if it stays. */
static bool carry_at_fault(TCGContext *s, TCGOp *op)
{
    TCGTemp *g = arg_temp(op->args[0]);
    TCGOp *use[MAX_RECIPE_USES], *q = op;
    bool valid = true;
    int n = 0;

    while ((q = QTAILQ_NEXT(q, link)) != NULL) {
        TCGFaultRecipe *r = op_fault_recipe(s, q);

        switch (op_global_use(s, q, g)) {
        case G_NEEDED:
            return false;
        case G_DONE:
            if (s->nb_fault_recipes + n > MAX_FAULT_RECIPES) {
                return false;
            }
            for (int i = 0; i < n; i++) {
                get_fault_recipe(s, use[i])->carry = g;
            }
            discard_instead(s, op);
            return true;
        case G_FAULT:
            /* The alignment check of @q itself may change the carry. */
            if (!valid || n == MAX_RECIPE_USES || !op_keeps_carry(s, q) ||
                (r && (r->carry || r->xor_in[0] == g || r->xor_in[1] == g ||
                       r->xor_in[2] == g))) {
                return false;
            }
            use[n++] = q;
            break;
        case G_PASS:
            if (q->opc == INDEX_op_insn_start || q->opc == INDEX_op_discard) {
                continue;
            }
            break;
        }
        if (!op_keeps_carry(s, q)) {
            valid = false;
        }
    }
    return false;
}

/*
 * Is @op the end of "xor g, d, a; xor t, a, b; andc g, g, t"?  That is the
 * signed overflow of the 32-bit addition d = a + b.  If so, set @in to d, a, b.
 */
static bool op_is_add_overflow(const TCGOp *op, TCGTemp *in[3])
{
    const TCGOp *x2 = QTAILQ_PREV(op, link);
    const TCGOp *x1 = x2 ? QTAILQ_PREV(x2, link) : NULL;
    TCGArg g = op->args[0], t = op->args[2];

    if (op->opc != INDEX_op_andc || TCGOP_TYPE(op) != TCG_TYPE_I32 ||
        op->args[1] != g || t == g || arg_temp(t)->kind != TEMP_EBB ||
        !(op->life & (DEAD_ARG << 2)) ||
        !x1 || x1->opc != INDEX_op_xor || TCGOP_TYPE(x1) != TCG_TYPE_I32 ||
        x1->args[0] != g ||
        x2->opc != INDEX_op_xor || TCGOP_TYPE(x2) != TCG_TYPE_I32 ||
        x2->args[0] != t) {
        return false;
    }
    for (int i = 1; i <= 2; i++) {
        for (int j = 1; j <= 2; j++) {
            TCGArg d = x1->args[3 - i], a = x1->args[i], b = x2->args[3 - j];

            if (a == x2->args[j] && a != g && b != g && d != g &&
                a != t && b != t && d != t) {
                in[0] = arg_temp(d);
                in[1] = arg_temp(a);
                in[2] = arg_temp(b);
                return true;
            }
        }
    }
    return false;
}

/*
 * @op is "xor g, a, b", maybe after "xor a, c, d", or as above: see if it is
 * enough to compute g at faults, from inputs that are live anyway or from
 * copies.
 */
static bool xor_at_fault(TCGContext *s, TCGOp *op, TCGTemp *copy[3],
                         TCGOp *copy_end[3])
{
    TCGTemp *g = arg_temp(op->args[0]);
    TCGTemp *in[3] = { arg_temp(op->args[1]), arg_temp(op->args[2]) };
    TCGType type = TCGOP_TYPE(op);
    bool overflow = op->opc == INDEX_op_andc;
    TCGTemp *value[3], *alt[3] = { };
    TCGOp *use[MAX_RECIPE_USES], *q = op;
    TCGTemp *from[MAX_RECIPE_USES][3];
    TCGOp *last[3] = { };
    TCGOp *prev = QTAILQ_PREV(op, link);
    bool drop_prev = false;
    int n = 0, nb_in = 2;

    if (overflow) {
        if (!op_is_add_overflow(op, in)) {
            return false;
        }
        nb_in = 3;
        drop_prev = true;
    } else if (prev && prev->opc == INDEX_op_xor && in[0] != in[1] &&
        TCGOP_TYPE(prev) == TCG_TYPE_I64) {
        for (int i = 0; i < 2; i++) {
            if (arg_temp(prev->args[0]) == in[i] &&
                in[i]->kind != TEMP_GLOBAL &&
                (op->life & (DEAD_ARG << (i + 1))) &&
                arg_temp(prev->args[1]) != in[i] &&
                arg_temp(prev->args[2]) != in[i]) {
                in[i] = arg_temp(prev->args[1]);
                in[2] = arg_temp(prev->args[2]);
                nb_in = 3;
                drop_prev = true;
                break;
            }
        }
    }
    for (int i = 0; i < nb_in; i++) {
        if (in[i] == g) {
            return false;
        }
        value[i] = in[i];
        if (in[i]->kind == TEMP_GLOBAL || in[i]->kind == TEMP_CONST) {
            alt[i] = in[i];
        }
    }

    while ((q = QTAILQ_NEXT(q, link)) != NULL) {
        TCGFaultRecipe *r = op_fault_recipe(s, q);
        TCGTemp *src = NULL;

        switch (op_global_use(s, q, g)) {
        case G_NEEDED:
            return false;
        case G_DONE:
            goto done;
        case G_FAULT:
            if (n == MAX_RECIPE_USES || r) {
                return false;
            }
            for (int i = 0; i < nb_in; i++) {
                from[n][i] = alt[i];
                if (!alt[i]) {
                    last[i] = q;
                }
            }
            use[n++] = q;
            break;
        case G_PASS:
            break;
        }

        /* Follow the value of each input from one global to another. */
        if (q->opc == INDEX_op_mov) {
            src = arg_temp(q->args[1]);
        }
        for (int i = 0; i < nb_in; i++) {
            bool same = src && (src == alt[i] || src == in[i]);

            if (alt[i] && op_writes_temp(q, alt[i])) {
                alt[i] = NULL;
            }
            if (same && arg_temp(q->args[0])->kind == TEMP_GLOBAL) {
                alt[i] = arg_temp(q->args[0]);
            }
        }
        for (int i = 0; i < nb_in; i++) {
            /* From here on this temp has another value. */
            if (op_writes_temp(q, in[i])) {
                in[i] = alt[i] ? alt[i] : g;
            }
        }
    }
    return false;

 done:
    if (s->nb_fault_recipes + n > MAX_FAULT_RECIPES) {
        return false;
    }
    for (int i = 0; i < nb_in; i++) {
        if (last[i] && (copy_end[i] || (copy[i] && copy[i]->type != type))) {
            /* The last copy is still in use. */
            return false;
        }
    }
    for (int i = 0; i < nb_in; i++) {
        TCGOp *mov, *end;
        TCGTemp *ts;

        if (!last[i]) {
            continue;
        }
        ts = copy[i];
        if (!ts) {
            /* Do not take a free temp, which other ops here may use. */
            ts = tcg_temp_alloc(s);
            ts->base_type = ts->type = type;
            ts->temp_allocated = 1;
            ts->kind = TEMP_EBB;
            copy[i] = ts;
        }
        mov = tcg_op_insert_before(s, op, INDEX_op_mov, type, 2);
        mov->args[0] = temp_arg(ts);
        mov->args[1] = temp_arg(value[i]);
        end = tcg_op_insert_after(s, last[i], INDEX_op_discard, type, 1);
        end->args[0] = temp_arg(ts);
        copy_end[i] = end;
        for (int j = 0; j < n; j++) {
            if (!from[j][i]) {
                from[j][i] = ts;
            }
        }
    }
    for (int j = 0; j < n; j++) {
        TCGFaultRecipe *r = get_fault_recipe(s, use[j]);

        r->xor_out = g;
        r->overflow = overflow;
        for (int i = 0; i < nb_in; i++) {
            r->xor_in[i] = from[j][i];
        }
    }
    if (overflow) {
        tcg_op_remove(s, QTAILQ_PREV(prev, link));
    }
    if (drop_prev) {
        tcg_op_remove(s, prev);
    }
    discard_instead(s, op);
    return true;
}

static bool arg_is_zero(TCGArg arg)
{
    TCGTemp *ts = arg_temp(arg);
    return ts->kind == TEMP_CONST && ts->val == 0;
}

/*
 * A flag that the next insns overwrite still has to be right if a guest load
 * or store in between faults.  Where the flag is the XOR of values that are
 * still around, or the overflow of their sum, or the host carry, leave it to
 * tcg_restore_lazy_globals().
 * Liveness must run again after a pass that returns true.
 *
 * Look only at XORs that follow the computation of a carry flag.  Run this
 * before reuse_carry_pass, as XOR changes the carry of some hosts.
 */
static bool xor_at_fault_pass(TCGContext *s)
{
    TCGTemp *copy[3] = { };
    TCGOp *copy_end[3] = { };
    TCGOp *op, *next;
    bool after_carry = false;
    bool changes = false;

    if (!tcg_lazy_globals || s->nb_indirects) {
        return false;
    }
    QTAILQ_FOREACH_SAFE(op, &s->ops, link, next) {
        switch (op->opc) {
        case INDEX_op_discard:
            for (int i = 0; i < 3; i++) {
                if (copy_end[i] == op) {
                    copy_end[i] = NULL;
                }
            }
            break;
        case INDEX_op_insn_start:
            after_carry = false;
            break;
        case INDEX_op_addci:
            after_carry = true;
            break;
        case INDEX_op_xor:
            if (after_carry && TCGOP_TYPE(op) == TCG_TYPE_I64 &&
                arg_temp(op->args[0])->kind == TEMP_GLOBAL) {
                changes |= xor_at_fault(s, op, copy, copy_end);
            }
            break;
        case INDEX_op_andc:
            if (after_carry && TCGOP_TYPE(op) == TCG_TYPE_I32 &&
                arg_temp(op->args[0])->kind == TEMP_GLOBAL) {
                changes |= xor_at_fault(s, op, copy, copy_end);
            }
            break;
        default:
            break;
        }
    }
    return changes;
}

/* Likewise for carry flags.  Run this after reuse_carry_pass. */
static bool carry_at_fault_pass(TCGContext *s)
{
    TCGOp *op, *next;
    bool changes = false;

    if (!tcg_lazy_globals || s->nb_indirects) {
        return false;
    }
    QTAILQ_FOREACH_SAFE(op, &s->ops, link, next) {
        if (op->opc == INDEX_op_addci &&
            arg_temp(op->args[0])->kind == TEMP_GLOBAL &&
            arg_is_zero(op->args[1]) && arg_is_zero(op->args[2])) {
            changes |= carry_at_fault(s, op);
        }
    }
    return changes;
}
#else
static bool xor_at_fault_pass(TCGContext *s)
{
    return false;
}

static bool carry_at_fault_pass(TCGContext *s)
{
    return false;
}
#endif

#ifdef TCG_TARGET_HAS_sub_flags
/* Is @op "args[0] = a OPC b" for I32, in either order? */
static bool op_is_i32_commutative(const TCGOp *op, TCGOpcode opc,
                                  TCGArg a, TCGArg b)
{
    return op && op->opc == opc && TCGOP_TYPE(op) == TCG_TYPE_I32 &&
           ((op->args[1] == a && op->args[2] == b) ||
            (op->args[1] == b && op->args[2] == a));
}

/* The liveness of the only output of @op. */
static TCGLifeData op_output_life(const TCGOp *op)
{
    return op->life & (DEAD_ARG | SYNC_ARG);
}

/* DEAD_ARG << n if one of the two inputs of @op is the last use of @arg. */
static TCGLifeData op_input_life(const TCGOp *op, TCGArg arg, int n)
{
    for (int i = 1; i <= 2; i++) {
        if (op->args[i] == arg && (op->life & (DEAD_ARG << i))) {
            return DEAD_ARG << n;
        }
    }
    return 0;
}

/* Before @op, do @a and @b have the same value, because of movs? */
static bool same_value_before(const TCGOp *op, TCGArg a, TCGArg b)
{
    for (int n = 0; a != b; n++) {
        const TCGOpDef *def;

        op = QTAILQ_PREV(op, link);
        if (!op || n == 32) {
            return false;
        }
        if (op->opc == INDEX_op_insn_start) {
            continue;
        }
        def = &tcg_op_defs[op->opc];
        if (op->opc == INDEX_op_call || op->opc == INDEX_op_discard ||
            (def->flags & (TCG_OPF_BB_END | TCG_OPF_BB_EXIT))) {
            return false;
        }
        for (int i = 0; i < def->nb_oargs; i++) {
            TCGArg o = op->args[i];

            if (o == a || o == b) {
                if (op->opc != INDEX_op_mov || TCGOP_TYPE(op) != TCG_TYPE_I32) {
                    return false;
                }
                if (o == a) {
                    a = op->args[1];
                } else {
                    b = op->args[1];
                }
            }
        }
    }
    return true;
}

/*
 * @op, the last use of the constant @arg in its basic block, goes away.
 * If there is an earlier one, the constant has to die there.
 */
static void const_dies_before(TCGOp *op, TCGArg arg)
{
    while ((op = QTAILQ_PREV(op, link)) != NULL) {
        const TCGOpDef *def = &tcg_op_defs[op->opc];
        int nb_o = def->nb_oargs, nb_i = def->nb_iargs;
        bool found = false;

        if ((def->flags & (TCG_OPF_BB_END | TCG_OPF_BB_EXIT)) &&
            !(def->flags & TCG_OPF_COND_BRANCH)) {
            return;
        }
        if (op->opc == INDEX_op_call) {
            nb_o = TCGOP_CALLO(op);
            nb_i = TCGOP_CALLI(op);
        }
        for (int i = nb_o; i < nb_o + nb_i; i++) {
            if (op->args[i] == arg) {
                op->life |= DEAD_ARG << i;
                found = true;
            }
        }
        if (found) {
            return;
        }
    }
}
#endif

/*
 * Guests with flags like Arm's compute them for a subtraction in pieces:
 *     d = a - b;  (z = d;)  c = a >= b;  v = d ^ a;  t = a ^ b;  v = v & t
 * Hosts that set such flags need fewer insns.  The result may replace an
 * input of the subtraction, if the rest uses a copy of that.  Run this after
 * liveness_pass_1, which has removed the flags that nothing reads.
 * Return true if it must run again.
 */
static bool sub_flags_pass(TCGContext *s)
{
    bool changes = false;
#ifdef TCG_TARGET_HAS_sub_flags
    TCGOp *c, *next;

    QTAILQ_FOREACH_SAFE(c, &s->ops, link, next) {
        TCGOp *d, *v1, *t, *v, *n;
        TCGLifeData life;
        TCGArg a, b;
        int nb_o;

        if (c->opc != INDEX_op_setcond || TCGOP_TYPE(c) != TCG_TYPE_I32 ||
            c->args[3] != TCG_COND_GEU) {
            continue;
        }
        a = c->args[1];
        b = c->args[2];
        d = QTAILQ_PREV(c, link);
        if (d && d->opc == INDEX_op_mov) {
            TCGOp *mov = d;

            d = QTAILQ_PREV(d, link);
            if (!d || mov->args[1] != d->args[0] ||
                mov->args[0] == a || mov->args[0] == b) {
                continue;
            }
        }
        if (!d || (d->opc != INDEX_op_add && d->opc != INDEX_op_sub) ||
            TCGOP_TYPE(d) != TCG_TYPE_I32 ||
            d->args[0] == a || d->args[0] == b ||
            arg_temp(a)->kind == TEMP_CONST) {
            continue;
        }
        if (d->opc == INDEX_op_add) {
            if (arg_temp(b)->kind != TEMP_CONST ||
                arg_temp(d->args[2])->kind != TEMP_CONST ||
                (uint32_t)(arg_temp(b)->val + arg_temp(d->args[2])->val)) {
                continue;
            }
        } else if (d->args[2] != b) {
            continue;
        }
        if (d->args[1] != a) {
            if (!same_value_before(d, d->args[1], a)) {
                continue;
            }
            /* The last use of d->args[1] may go away. */
            changes = true;
        }

        /* An overflow flag may follow. */
        v1 = QTAILQ_NEXT(c, link);
        t = v1 ? QTAILQ_NEXT(v1, link) : NULL;
        v = t ? QTAILQ_NEXT(t, link) : NULL;
        if (c->args[0] != a && c->args[0] != b && c->args[0] != d->args[0] &&
            op_is_i32_commutative(v1, INDEX_op_xor, d->args[0], a) &&
            v1->args[0] != a && v1->args[0] != b &&
            op_is_i32_commutative(t, INDEX_op_xor, a, b) &&
            op_is_i32_commutative(v, INDEX_op_and, v1->args[0], t->args[0]) &&
            v->args[0] == v1->args[0] && v->args[0] != c->args[0] &&
            v->args[0] != d->args[0] && arg_temp(v->args[0])->only_sign &&
            (t->args[0] == v->args[1]
             ? v->life & (DEAD_ARG << 1) : v->life & (DEAD_ARG << 2))) {
            n = tcg_op_insert_before(s, d, INDEX_op_sub_cv, TCG_TYPE_I32, 5);
            nb_o = 3;
            n->args[2] = v->args[0];
            life = op_output_life(v) << 2;
            life |= op_input_life(v1, a, 3) | op_input_life(t, a, 3);
            life |= op_input_life(v1, b, 4) | op_input_life(t, b, 4);
            /* The last use of d goes away. */
            changes |= op_input_life(v1, d->args[0], 0) != 0;
            next = QTAILQ_NEXT(v, link);
            tcg_op_remove(s, v1);
            tcg_op_remove(s, t);
            tcg_op_remove(s, v);
        } else {
            n = tcg_op_insert_before(s, d, INDEX_op_sub_c, TCG_TYPE_I32, 4);
            nb_o = 2;
            life = 0;
        }
        n->args[0] = d->args[0];
        n->args[1] = c->args[0];
        n->args[nb_o] = a;
        n->args[nb_o + 1] = b;
        /* Usually this is all that changes, and liveness need not run again. */
        n->life = life | op_output_life(d) | op_output_life(c) << 1 |
                  op_input_life(c, a, nb_o) | op_input_life(c, b, nb_o + 1);
        if (d->opc == INDEX_op_add && (d->life & (DEAD_ARG << 2))) {
            const_dies_before(d, d->args[2]);
        }
        n->output_pref[0] = d->output_pref[0];
        n->output_pref[1] = c->output_pref[0];
        tcg_op_remove(s, d);
        tcg_op_remove(s, c);
    }
#endif
    return changes;
}

/* Liveness analysis: Convert indirect regs to direct temporaries.  */
static bool __attribute__((noinline))
liveness_pass_2(TCGContext *s)
{
    int nb_globals = s->nb_globals;
    int nb_temps, i;
    bool changes = false;
    TCGOp *op, *op_next;

    /* Create a temporary for each indirect global.  */
    for (i = 0; i < nb_globals; ++i) {
        TCGTemp *its = &s->temps[i];
        if (its->indirect_reg) {
            TCGTemp *dts = tcg_temp_alloc(s);
            dts->type = its->type;
            dts->base_type = its->base_type;
            dts->temp_subindex = its->temp_subindex;
            dts->kind = TEMP_EBB;
            its->state_ptr = dts;
        } else {
            its->state_ptr = NULL;
        }
        /* All globals begin dead.  */
        its->state = TS_DEAD;
    }
    for (nb_temps = s->nb_temps; i < nb_temps; ++i) {
        TCGTemp *its = &s->temps[i];
        its->state_ptr = NULL;
        its->state = TS_DEAD;
    }

    QTAILQ_FOREACH_SAFE(op, &s->ops, link, op_next) {
        TCGOpcode opc = op->opc;
        const TCGOpDef *def = &tcg_op_defs[opc];
        TCGLifeData arg_life = op->life;
        int nb_iargs, nb_oargs, call_flags;
        TCGTemp *arg_ts, *dir_ts;

        if (opc == INDEX_op_call) {
            nb_oargs = TCGOP_CALLO(op);
            nb_iargs = TCGOP_CALLI(op);
            call_flags = tcg_call_flags(op);
        } else {
            nb_iargs = def->nb_iargs;
            nb_oargs = def->nb_oargs;

            /* Set flags similar to how calls require.  */
            if (def->flags & TCG_OPF_COND_BRANCH) {
                /* Like reading globals: sync_globals */
                call_flags = TCG_CALL_NO_WRITE_GLOBALS;
            } else if (def->flags & TCG_OPF_BB_END) {
                /* Like writing globals: save_globals */
                call_flags = 0;
            } else if (def->flags & TCG_OPF_SIDE_EFFECTS) {
                /* Like reading globals: sync_globals */
                call_flags = TCG_CALL_NO_WRITE_GLOBALS;
            } else {
                /* No effect on globals.  */
                call_flags = (TCG_CALL_NO_READ_GLOBALS |
                              TCG_CALL_NO_WRITE_GLOBALS);
            }
        }

        /* Make sure that input arguments are available.  */
        for (i = nb_oargs; i < nb_iargs + nb_oargs; i++) {
            arg_ts = arg_temp(op->args[i]);
            dir_ts = arg_ts->state_ptr;
            if (dir_ts && arg_ts->state == TS_DEAD) {
                TCGOp *lop = tcg_op_insert_before(s, op, INDEX_op_ld,
                                                  arg_ts->type, 3);

                lop->args[0] = temp_arg(dir_ts);
                lop->args[1] = temp_arg(arg_ts->mem_base);
                lop->args[2] = arg_ts->mem_offset;

                /* Loaded, but synced with memory.  */
                arg_ts->state = TS_MEM;
            }
        }

        /* Perform input replacement, and mark inputs that became dead.
           No action is required except keeping temp_state up to date
           so that we reload when needed.  */
        for (i = nb_oargs; i < nb_iargs + nb_oargs; i++) {
            arg_ts = arg_temp(op->args[i]);
            dir_ts = arg_ts->state_ptr;
            if (dir_ts) {
                op->args[i] = temp_arg(dir_ts);
                changes = true;
                if (IS_DEAD_ARG(i)) {
                    arg_ts->state = TS_DEAD;
                }
            }
        }

        /* Liveness analysis should ensure that the following are
           all correct, for call sites and basic block end points.  */
        if (call_flags & TCG_CALL_NO_READ_GLOBALS) {
            /* Nothing to do */
        } else if (call_flags & TCG_CALL_NO_WRITE_GLOBALS) {
            for (i = 0; i < nb_globals; ++i) {
                /* Liveness should see that globals are synced back,
                   that is, either TS_DEAD or TS_MEM.  */
                arg_ts = &s->temps[i];
                tcg_debug_assert(arg_ts->state_ptr == 0
                                 || arg_ts->state != 0);
            }
        } else {
            for (i = 0; i < nb_globals; ++i) {
                /* Liveness should see that globals are saved back,
                   that is, TS_DEAD, waiting to be reloaded.  */
                arg_ts = &s->temps[i];
                tcg_debug_assert(arg_ts->state_ptr == 0
                                 || arg_ts->state == TS_DEAD);
            }
        }

        /* Outputs become available.  */
        if (opc == INDEX_op_mov) {
            arg_ts = arg_temp(op->args[0]);
            dir_ts = arg_ts->state_ptr;
            if (dir_ts) {
                op->args[0] = temp_arg(dir_ts);
                changes = true;

                /* The output is now live and modified.  */
                arg_ts->state = 0;

                if (NEED_SYNC_ARG(0)) {
                    TCGOp *sop = tcg_op_insert_after(s, op, INDEX_op_st,
                                                     arg_ts->type, 3);
                    TCGTemp *out_ts = dir_ts;

                    if (IS_DEAD_ARG(0)) {
                        out_ts = arg_temp(op->args[1]);
                        arg_ts->state = TS_DEAD;
                        tcg_op_remove(s, op);
                    } else {
                        arg_ts->state = TS_MEM;
                    }

                    sop->args[0] = temp_arg(out_ts);
                    sop->args[1] = temp_arg(arg_ts->mem_base);
                    sop->args[2] = arg_ts->mem_offset;
                } else {
                    tcg_debug_assert(!IS_DEAD_ARG(0));
                }
            }
        } else {
            for (i = 0; i < nb_oargs; i++) {
                arg_ts = arg_temp(op->args[i]);
                dir_ts = arg_ts->state_ptr;
                if (!dir_ts) {
                    continue;
                }
                op->args[i] = temp_arg(dir_ts);
                changes = true;

                /* The output is now live and modified.  */
                arg_ts->state = 0;

                /* Sync outputs upon their last write.  */
                if (NEED_SYNC_ARG(i)) {
                    TCGOp *sop = tcg_op_insert_after(s, op, INDEX_op_st,
                                                     arg_ts->type, 3);

                    sop->args[0] = temp_arg(dir_ts);
                    sop->args[1] = temp_arg(arg_ts->mem_base);
                    sop->args[2] = arg_ts->mem_offset;

                    arg_ts->state = TS_MEM;
                }
                /* Drop outputs that are dead.  */
                if (IS_DEAD_ARG(i)) {
                    arg_ts->state = TS_DEAD;
                }
            }
        }
    }

    return changes;
}

static void temp_allocate_frame(TCGContext *s, TCGTemp *ts)
{
    intptr_t off;
    int size, align;

    /* When allocating an object, look at the full type. */
    size = tcg_type_size(ts->base_type);
    switch (ts->base_type) {
    case TCG_TYPE_I32:
        align = 4;
        break;
    case TCG_TYPE_I64:
    case TCG_TYPE_V64:
        align = 8;
        break;
    case TCG_TYPE_I128:
    case TCG_TYPE_V128:
    case TCG_TYPE_V256:
        /*
         * Note that we do not require aligned storage for V256,
         * and that we provide alignment for I128 to match V128,
         * even if that's above what the host ABI requires.
         */
        align = 16;
        break;
    default:
        g_assert_not_reached();
    }

    /*
     * Assume the stack is sufficiently aligned.
     * This affects e.g. ARM NEON, where we have 8 byte stack alignment
     * and do not require 16 byte vector alignment.  This seems slightly
     * easier than fully parameterizing the above switch statement.
     */
    align = MIN(TCG_TARGET_STACK_ALIGN, align);
    off = ROUND_UP(s->current_frame_offset, align);

    /* If we've exhausted the stack frame, restart with a smaller TB. */
    if (off + size > s->frame_end) {
        tcg_raise_tb_overflow(s);
    }
    s->current_frame_offset = off + size;
#if defined(__sparc__)
    off += TCG_TARGET_STACK_BIAS;
#endif

    /* If the object was subdivided, assign memory to all the parts. */
    if (ts->base_type != ts->type) {
        int part_size = tcg_type_size(ts->type);
        int part_count = size / part_size;

        /*
         * Each part is allocated sequentially in tcg_temp_new_internal.
         * Jump back to the first part by subtracting the current index.
         */
        ts -= ts->temp_subindex;
        for (int i = 0; i < part_count; ++i) {
            ts[i].mem_offset = off + i * part_size;
            ts[i].mem_base = s->frame_temp;
            ts[i].mem_allocated = 1;
        }
    } else {
        ts->mem_offset = off;
        ts->mem_base = s->frame_temp;
        ts->mem_allocated = 1;
    }
}

/* Assign @reg to @ts, and update reg_to_temp[]. */
static void set_temp_val_reg(TCGContext *s, TCGTemp *ts, TCGReg reg)
{
    if (ts->val_type == TEMP_VAL_REG) {
        TCGReg old = ts->reg;
        tcg_debug_assert(s->reg_to_temp[old] == ts);
        if (old == reg) {
            return;
        }
        s->reg_to_temp[old] = NULL;
    }
    tcg_debug_assert(s->reg_to_temp[reg] == NULL);
    s->reg_to_temp[reg] = ts;
    ts->val_type = TEMP_VAL_REG;
    ts->reg = reg;
}

/* Assign a non-register value type to @ts, and update reg_to_temp[]. */
static void set_temp_val_nonreg(TCGContext *s, TCGTemp *ts, TCGTempVal type)
{
    tcg_debug_assert(type != TEMP_VAL_REG);
    if (ts->val_type == TEMP_VAL_REG) {
        TCGReg reg = ts->reg;
        tcg_debug_assert(s->reg_to_temp[reg] == ts);
        s->reg_to_temp[reg] = NULL;
    }
    ts->val_type = type;
}

static void temp_load(TCGContext *, TCGTemp *, TCGRegSet, TCGRegSet, TCGRegSet);

/* Mark a temporary as free or dead.  If 'free_or_dead' is negative,
   mark it free; otherwise mark it dead.  */
static void temp_free_or_dead(TCGContext *s, TCGTemp *ts, int free_or_dead)
{
    TCGTempVal new_type;

    switch (ts->kind) {
    case TEMP_FIXED:
        return;
    case TEMP_GLOBAL:
    case TEMP_TB:
        new_type = TEMP_VAL_MEM;
        break;
    case TEMP_EBB:
        new_type = free_or_dead < 0 ? TEMP_VAL_MEM : TEMP_VAL_DEAD;
        break;
    case TEMP_CONST:
        new_type = TEMP_VAL_CONST;
        break;
    default:
        g_assert_not_reached();
    }
    set_temp_val_nonreg(s, ts, new_type);
}

/* Mark a temporary as dead.  */
static inline void temp_dead(TCGContext *s, TCGTemp *ts)
{
    temp_free_or_dead(s, ts, 1);
}

/* Sync a temporary to memory. 'allocated_regs' is used in case a temporary
   registers needs to be allocated to store a constant.  If 'free_or_dead'
   is non-zero, subsequently release the temporary; if it is positive, the
   temp is dead; if it is negative, the temp is free.  */
static void temp_sync(TCGContext *s, TCGTemp *ts, TCGRegSet allocated_regs,
                      TCGRegSet preferred_regs, int free_or_dead)
{
    if (!temp_readonly(ts) && !ts->mem_coherent) {
        if (!ts->mem_allocated) {
            temp_allocate_frame(s, ts);
        }
        switch (ts->val_type) {
        case TEMP_VAL_CONST:
            /* If we're going to free the temp immediately, then we won't
               require it later in a register, so attempt to store the
               constant to memory directly.  */
            if (free_or_dead
                && tcg_out_sti(s, ts->type, ts->val,
                               ts->mem_base->reg, ts->mem_offset)) {
                break;
            }
            temp_load(s, ts, tcg_target_available_regs[ts->type],
                      allocated_regs, preferred_regs);
            /* fallthrough */

        case TEMP_VAL_REG:
            tcg_out_st(s, ts->type, ts->reg,
                       ts->mem_base->reg, ts->mem_offset);
            break;

        case TEMP_VAL_MEM:
            break;

        case TEMP_VAL_DEAD:
        default:
            g_assert_not_reached();
        }
        ts->mem_coherent = 1;
    }
    if (free_or_dead) {
        temp_free_or_dead(s, ts, free_or_dead);
    }
}

/* free register 'reg' by spilling the corresponding temporary if necessary */
static void tcg_reg_free(TCGContext *s, TCGReg reg, TCGRegSet allocated_regs)
{
    TCGTemp *ts = s->reg_to_temp[reg];
    if (ts != NULL) {
        temp_sync(s, ts, allocated_regs, 0, -1);
    }
}

/* Distance to assume for a value that is only stored at the block end. */
#define TCG_SPILL_DIST_GLOBAL   20
/* A spill that needs a store counts as if the use were this much sooner. */
#define TCG_SPILL_STORE_DIV     4

/* How good it is to spill @ts: larger is better. */
static uint32_t tcg_spill_score(TCGContext *s, TCGTemp *ts)
{
    bool clean = temp_readonly(ts) || ts->mem_coherent;
    uint32_t dist;

    if (ts->next_use == UINT32_MAX) {
        return clean ? UINT32_MAX
                     : TCG_SPILL_DIST_GLOBAL * TCG_SPILL_STORE_DIV;
    }
    dist = ts->next_use - s->op_pos + 1;
    return clean ? dist * TCG_SPILL_STORE_DIV : dist;
}

/**
 * tcg_reg_alloc:
 * @required_regs: Set of registers in which we must allocate.
 * @allocated_regs: Set of registers which must be avoided.
 * @preferred_regs: Set of registers we should prefer.
 * @rev: True if we search the registers in "indirect" order.
 *
 * The allocated register must be in @required_regs & ~@allocated_regs,
 * but if we can put it in @preferred_regs we may save a move later.
 */
static TCGReg tcg_reg_alloc(TCGContext *s, TCGRegSet required_regs,
                            TCGRegSet allocated_regs,
                            TCGRegSet preferred_regs, bool rev)
{
    int i, j, f, n = ARRAY_SIZE(tcg_target_reg_alloc_order);
    TCGRegSet reg_ct[2];
    const int *order;

    reg_ct[1] = required_regs & ~allocated_regs;
    tcg_debug_assert(reg_ct[1] != 0);
    reg_ct[0] = reg_ct[1] & preferred_regs;

    /* Skip the preferred_regs option if it cannot be satisfied,
       or if the preference made no difference.  */
    f = reg_ct[0] == 0 || reg_ct[0] == reg_ct[1];

    order = rev ? indirect_reg_alloc_order : tcg_target_reg_alloc_order;

    /* Try free registers, preferences first.  */
    for (j = f; j < 2; j++) {
        TCGRegSet set = reg_ct[j];

        if (tcg_regset_single(set)) {
            /* One register in the set.  */
            TCGReg reg = tcg_regset_first(set);
            if (s->reg_to_temp[reg] == NULL) {
                return reg;
            }
        } else {
            for (i = 0; i < n; i++) {
                TCGReg reg = order[i];
                if (s->reg_to_temp[reg] == NULL &&
                    tcg_regset_test_reg(set, reg)) {
                    return reg;
                }
            }
        }
    }

    /*
     * We must spill something.  Take the value that is needed last, but
     * count one that must also be stored as needed sooner.
     */
    for (j = f; j < 2; j++) {
        TCGReg best = -1;
        uint32_t best_score = 0;

        for (i = 0; i < n; i++) {
            TCGReg reg = order[i];

            if (tcg_regset_test_reg(reg_ct[j], reg)) {
                uint32_t score = tcg_spill_score(s, s->reg_to_temp[reg]);

                if (best == -1 || score > best_score) {
                    best = reg;
                    best_score = score;
                }
            }
        }
        if (best != -1) {
            tcg_reg_free(s, best, allocated_regs);
            return best;
        }
    }

    g_assert_not_reached();
}

static TCGReg tcg_reg_alloc_pair(TCGContext *s, TCGRegSet required_regs,
                                 TCGRegSet allocated_regs,
                                 TCGRegSet preferred_regs, bool rev)
{
    int i, j, k, fmin, n = ARRAY_SIZE(tcg_target_reg_alloc_order);
    TCGRegSet reg_ct[2];
    const int *order;

    /* Ensure that if I is not in allocated_regs, I+1 is not either. */
    reg_ct[1] = required_regs & ~(allocated_regs | (allocated_regs >> 1));
    tcg_debug_assert(reg_ct[1] != 0);
    reg_ct[0] = reg_ct[1] & preferred_regs;

    order = rev ? indirect_reg_alloc_order : tcg_target_reg_alloc_order;

    /*
     * Skip the preferred_regs option if it cannot be satisfied,
     * or if the preference made no difference.
     */
    k = reg_ct[0] == 0 || reg_ct[0] == reg_ct[1];

    /*
     * Minimize the number of flushes by looking for 2 free registers first,
     * then a single flush, then two flushes.
     */
    for (fmin = 2; fmin >= 0; fmin--) {
        for (j = k; j < 2; j++) {
            TCGRegSet set = reg_ct[j];

            for (i = 0; i < n; i++) {
                TCGReg reg = order[i];

                if (tcg_regset_test_reg(set, reg)) {
                    int f = !s->reg_to_temp[reg] + !s->reg_to_temp[reg + 1];
                    if (f >= fmin) {
                        tcg_reg_free(s, reg, allocated_regs);
                        tcg_reg_free(s, reg + 1, allocated_regs);
                        return reg;
                    }
                }
            }
        }
    }
    g_assert_not_reached();
}

/* Make sure the temporary is in a register.  If needed, allocate the register
   from DESIRED while avoiding ALLOCATED.  */
static void temp_load(TCGContext *s, TCGTemp *ts, TCGRegSet desired_regs,
                      TCGRegSet allocated_regs, TCGRegSet preferred_regs)
{
    TCGReg reg;

    switch (ts->val_type) {
    case TEMP_VAL_REG:
        return;
    case TEMP_VAL_CONST:
        reg = tcg_reg_alloc(s, desired_regs, allocated_regs,
                            preferred_regs, ts->indirect_base);
        if (ts->type <= TCG_TYPE_I64) {
            tcg_out_movi(s, ts->type, reg, ts->val);
        } else {
            uint64_t val = ts->val;
            MemOp vece = MO_64;

            /*
             * Find the minimal vector element that matches the constant.
             * The targets will, in general, have to do this search anyway,
             * do this generically.
             */
            if (val == dup_const(MO_8, val)) {
                vece = MO_8;
            } else if (val == dup_const(MO_16, val)) {
                vece = MO_16;
            } else if (val == dup_const(MO_32, val)) {
                vece = MO_32;
            }

            tcg_out_dupi_vec(s, ts->type, vece, reg, ts->val);
        }
        ts->mem_coherent = 0;
        break;
    case TEMP_VAL_MEM:
        if (!ts->mem_allocated) {
            temp_allocate_frame(s, ts);
        }
        reg = tcg_reg_alloc(s, desired_regs, allocated_regs,
                            preferred_regs, ts->indirect_base);
        tcg_out_ld(s, ts->type, reg, ts->mem_base->reg, ts->mem_offset);
        ts->mem_coherent = 1;
        break;
    case TEMP_VAL_DEAD:
    default:
        g_assert_not_reached();
    }
    set_temp_val_reg(s, ts, reg);
}

/* Save a temporary to memory. 'allocated_regs' is used in case a
   temporary registers needs to be allocated to store a constant.  */
static void temp_save(TCGContext *s, TCGTemp *ts, TCGRegSet allocated_regs)
{
    /* The liveness analysis already ensures that globals are back
       in memory. Keep an tcg_debug_assert for safety. */
    tcg_debug_assert(ts->val_type == TEMP_VAL_MEM || temp_readonly(ts));
}

/* save globals to their canonical location and assume they can be
   modified be the following code. 'allocated_regs' is used in case a
   temporary registers needs to be allocated to store a constant. */
static void save_globals(TCGContext *s, TCGRegSet allocated_regs)
{
    int i, n;

    for (i = 0, n = s->nb_globals; i < n; i++) {
        temp_save(s, &s->temps[i], allocated_regs);
    }
}

/* sync globals to their canonical location and assume they can be
   read by the following code. 'allocated_regs' is used in case a
   temporary registers needs to be allocated to store a constant. */
static void sync_globals(TCGContext *s, TCGRegSet allocated_regs)
{
    int i, n;

    for (i = 0, n = s->nb_globals; i < n; i++) {
        TCGTemp *ts = &s->temps[i];
        tcg_debug_assert(ts->val_type != TEMP_VAL_REG
                         || ts->kind == TEMP_FIXED
                         || ts->mem_coherent);
    }
}

#ifdef TCG_TARGET_HAS_INLINE_QEMU_LDST
static void lazy_put_uleb128(GByteArray *a, uint32_t val)
{
    do {
        uint8_t byte = val & 0x7f;

        val >>= 7;
        byte |= val ? 0x80 : 0;
        g_byte_array_append(a, &byte, 1);
    } while (val);
}

static uint32_t lazy_get_uleb128(const uint8_t **pp)
{
    uint32_t val = 0;
    int shift = 0;
    uint8_t byte;

    do {
        byte = *(*pp)++;
        val |= (uint32_t)(byte & 0x7f) << shift;
        shift += 7;
    } while (byte & 0x80);
    return val;
}

/* What register R holds: a global of 4 or 8 bytes at OFS in env.  Not 0. */
#define LAZY_REG(OFS, IS64)  ((uint32_t)(OFS) * 2 + (IS64) + 1)
#define LAZY_REG_OFS(X)      (((X) - 1) / 2)
#define LAZY_REG_IS64(X)     (((X) - 1) & 1)

/*
 * A TCGFaultRecipe with the inputs where they are at the access: the value
 * of host register @reg if @kind is LAZY_IN_REG, the 8 bytes at that address
 * plus @val if it is LAZY_IN_MEM, 4 if it is LAZY_IN_MEM32, or @val itself.
 */
typedef struct LazyRecipe {
    uint32_t carry;         /* LAZY_REG, or 0 */
    uint32_t xor_out;       /* LAZY_REG, or 0 */
    bool overflow;
    uint32_t loop_cmp;      /* LAZY_REG, or 0 */
    uint32_t loop_val;      /* what to write there if @loop_reg >= 0 */
    uint32_t loop_reg;
    uint32_t nb_in;
    struct {
        enum { LAZY_IN_CONST, LAZY_IN_REG, LAZY_IN_MEM, LAZY_IN_MEM32 } kind;
        uint32_t reg;
        uint64_t val;
    } in[3];
} LazyRecipe;

static void lazy_put_recipe(GByteArray *a, const LazyRecipe *r)
{
    lazy_put_uleb128(a, r->nb_in * 8 + (r->loop_cmp != 0) * 4 +
                        r->overflow * 2 + (r->carry != 0));
    if (r->loop_cmp) {
        lazy_put_uleb128(a, r->loop_cmp);
        lazy_put_uleb128(a, r->loop_val);
        lazy_put_uleb128(a, r->loop_reg);
    }
    if (r->carry) {
        lazy_put_uleb128(a, r->carry);
    }
    if (r->nb_in) {
        lazy_put_uleb128(a, r->xor_out);
        for (int i = 0; i < r->nb_in; i++) {
            lazy_put_uleb128(a, r->in[i].reg * 4 + r->in[i].kind);
            if (r->in[i].kind != LAZY_IN_REG) {
                lazy_put_uleb128(a, r->in[i].val);
                lazy_put_uleb128(a, r->in[i].val >> 32);
            }
        }
    }
}

static void lazy_get_recipe(const uint8_t **pp, LazyRecipe *r)
{
    uint32_t val = lazy_get_uleb128(pp);

    *r = (LazyRecipe) { .nb_in = val / 8, .overflow = val & 2 };
    if (val & 4) {
        r->loop_cmp = lazy_get_uleb128(pp);
        r->loop_val = lazy_get_uleb128(pp);
        r->loop_reg = lazy_get_uleb128(pp);
    }
    if (val & 1) {
        r->carry = lazy_get_uleb128(pp);
    }
    if (r->nb_in) {
        r->xor_out = lazy_get_uleb128(pp);
        for (int i = 0; i < r->nb_in; i++) {
            val = lazy_get_uleb128(pp);
            r->in[i].reg = val / 4;
            r->in[i].kind = val % 4;
            if (r->in[i].kind != LAZY_IN_REG) {
                r->in[i].val = lazy_get_uleb128(pp);
                r->in[i].val |= (uint64_t)lazy_get_uleb128(pp) << 32;
            }
        }
    }
}

static void lazy_write(void *env, uint32_t lazy_reg, uint64_t val)
{
    void *dst = env + LAZY_REG_OFS(lazy_reg);

    if (LAZY_REG_IS64(lazy_reg)) {
        *(uint64_t *)dst = val;
    } else {
        *(uint32_t *)dst = val;
    }
}

/* Before any register is written to env, as an input may be there. */
static void lazy_run_recipe(const LazyRecipe *r, void *env,
                            const TCGFaultRegs *host)
{
    uint64_t in[3] = { }, val;

    for (int i = 0; i < r->nb_in; i++) {
        uintptr_t addr = host->reg[r->in[i].reg] + r->in[i].val;

        switch (r->in[i].kind) {
        case LAZY_IN_CONST:
            in[i] = r->in[i].val;
            break;
        case LAZY_IN_REG:
            in[i] = host->reg[r->in[i].reg];
            break;
        case LAZY_IN_MEM:
            in[i] = *(uint64_t *)addr;
            break;
        case LAZY_IN_MEM32:
            in[i] = *(uint32_t *)addr;
            break;
        }
    }
    if (r->overflow) {
        val = (in[0] ^ in[1]) & ~(in[1] ^ in[2]);
    } else {
        val = in[0] ^ in[1] ^ in[2];
    }
    if (r->nb_in) {
        lazy_write(env, r->xor_out, val);
    }
    if (r->carry) {
        lazy_write(env, r->carry, host->carry);
    }
    if (r->loop_cmp && (int32_t)host->reg[r->loop_reg] >= 0) {
        lazy_write(env, r->loop_cmp, r->loop_val);
    }
}

/* Where the inputs of the recipe of @op are now. */
static void tcg_find_recipe(TCGContext *s, const TCGOp *op, LazyRecipe *out)
{
    const TCGFaultRecipe *r;

    *out = (LazyRecipe) { };
#ifdef TCG_TARGET_HAS_loop_turn_reg
    if (s->loop_top && s->loop_turn_cmp) {
        out->loop_cmp = LAZY_REG(s->loop_cmp.offset, false);
        out->loop_val = s->loop_turn_cmp;
        out->loop_reg = s->loop_turn_reg;
    }
#endif
    if (!op->fault_recipe) {
        return;
    }
    r = &s->fault_recipes[op->fault_recipe - 1];
    if (r->carry) {
        tcg_debug_assert(s->carry_live);
        out->carry = LAZY_REG(r->carry->mem_offset,
                              r->carry->type == TCG_TYPE_I64);
    }
    if (!r->xor_out) {
        return;
    }
    out->xor_out = LAZY_REG(r->xor_out->mem_offset,
                            r->xor_out->type == TCG_TYPE_I64);
    out->overflow = r->overflow;
    for (int i = 0; i < ARRAY_SIZE(r->xor_in) && r->xor_in[i]; i++) {
        const TCGTemp *ts = r->xor_in[i];

        out->nb_in++;
        if (ts->kind == TEMP_CONST) {
            out->in[i].kind = LAZY_IN_CONST;
            out->in[i].val = ts->val;
            continue;
        }
        switch (ts->val_type) {
        case TEMP_VAL_CONST:
            out->in[i].kind = LAZY_IN_CONST;
            out->in[i].val = ts->val;
            break;
        case TEMP_VAL_REG:
            if (ts->reg < TCG_TARGET_NB_FAULT_REGS) {
                out->in[i].kind = LAZY_IN_REG;
                out->in[i].reg = ts->reg;
                break;
            }
            /* tcg_find_lazy_globals stored it. */
            g_assert(ts->mem_coherent);
            /* fall through */
        case TEMP_VAL_MEM:
            g_assert(ts->mem_base->reg < TCG_TARGET_NB_FAULT_REGS);
            out->in[i].kind = ts->type == TCG_TYPE_I64 ? LAZY_IN_MEM
                                                       : LAZY_IN_MEM32;
            out->in[i].reg = ts->mem_base->reg;
            out->in[i].val = ts->mem_offset;
            break;
        default:
            g_assert_not_reached();
        }
    }
}

/*
 * Compute which host registers hold globals that are newer than their copy
 * in env: regs[r] is a LAZY_REG, or 0.  Anything else that is not in env
 * (constants, and globals in vector registers) is stored now.
 *
 * This describes the registers before the outputs of the load or store are
 * allocated.  That may spill one of these registers and make it the
 * destination of the load, and the description still has to hold when the
 * access faults.  It does as long as nothing from here to the access writes
 * to a host register: allocating the outputs emits only stores to env, and
 * tcg_target_qemu_ldst_fault_keeps_regs() promises that the access is the
 * first insn of the operation itself.
 */
static void tcg_find_lazy_globals(TCGContext *s, TCGRegSet allocated_regs,
                                  uint32_t regs[TCG_TARGET_NB_FAULT_REGS])
{
    /*
     * Loading a constant may spill another global: do this first.
     * Scan for constants only if there may be one.
     */
    if (s->lazy_const) {
        s->lazy_const = false;
        for (int i = 0, n = s->nb_globals; i < n; i++) {
            TCGTemp *ts = &s->temps[i];

            if (ts->kind == TEMP_GLOBAL && ts->val_type == TEMP_VAL_CONST) {
                temp_sync(s, ts, allocated_regs, 0, 0);
            }
        }
    }
    for (int r = TCG_TARGET_NB_FAULT_REGS; r < TCG_TARGET_NB_REGS; r++) {
        TCGTemp *ts = s->reg_to_temp[r];

        if (ts && ts->kind == TEMP_GLOBAL) {
            temp_sync(s, ts, allocated_regs, 0, 0);
        }
    }

    for (int r = 0; r < TCG_TARGET_NB_FAULT_REGS; r++) {
        TCGTemp *ts = s->reg_to_temp[r];

        regs[r] = 0;
        if (ts && ts->kind == TEMP_GLOBAL && !ts->mem_coherent) {
            tcg_debug_assert(ts->val_type == TEMP_VAL_REG && ts->reg == r);
            tcg_debug_assert(ts->mem_base == tcgv_ptr_temp(tcg_env));
            tcg_debug_assert(ts->type == TCG_TYPE_I32 ||
                             ts->type == TCG_TYPE_I64);
            tcg_debug_assert(ts->mem_offset >= 0 &&
                             ts->mem_offset < INT32_MAX / 2);
            regs[r] = LAZY_REG(ts->mem_offset, ts->type == TCG_TYPE_I64);
        }
    }
}

/*
 * Note that globals are in @regs at the guest access whose insn is at host
 * code offset @insn of the current TB, of an operation that ends at @end.
 * Each record is uleb128: insn minus the previous end, end minus insn, the
 * number of registers whose contents changed since the previous record times
 * 2, plus 1 if there is a recipe, LAZY_REG * TCG_TARGET_NB_FAULT_REGS + reg
 * for each register, and the recipe, see lazy_put_recipe.
 */
static void tcg_record_lazy_globals(TCGContext *s, uint32_t insn, uint32_t end,
                                    const uint32_t *regs,
                                    const LazyRecipe *recipe)
{
    bool has_recipe = recipe->carry || recipe->nb_in || recipe->loop_cmp;
    int n = 0;

    for (int r = 0; r < TCG_TARGET_NB_FAULT_REGS; r++) {
        n += regs[r] != s->lazy_regs[r];
    }
    lazy_put_uleb128(s->lazy_data, insn - s->lazy_end);
    lazy_put_uleb128(s->lazy_data, end - insn);
    lazy_put_uleb128(s->lazy_data, n * 2 + has_recipe);
    for (int r = 0; r < TCG_TARGET_NB_FAULT_REGS; r++) {
        if (regs[r] != s->lazy_regs[r]) {
            lazy_put_uleb128(s->lazy_data,
                             regs[r] * TCG_TARGET_NB_FAULT_REGS + r);
            s->lazy_regs[r] = regs[r];
        }
    }
    if (has_recipe) {
        lazy_put_recipe(s->lazy_data, recipe);
    }
    s->lazy_end = end;
    s->lazy_count++;
}

/*
 * A guest access at host code offset @off of a TB faulted: write to @env the
 * globals that were only in host registers.  @p is the TB's lazy data,
 * with @n records.  This runs in a signal handler: it uses nothing but its
 * arguments, and the records do not change once the TB is published.
 */
void tcg_restore_lazy_globals(const uint8_t *p, uint32_t n, uint32_t off,
                              void *env, const TCGFaultRegs *host)
{
    uint32_t regs[TCG_TARGET_NB_FAULT_REGS] = { };
    LazyRecipe recipe;
    uint32_t pos = 0;

    for (uint32_t i = 0; i < n; i++) {
        uint32_t insn = pos + lazy_get_uleb128(&p);
        uint32_t end = insn + lazy_get_uleb128(&p);

        uint32_t count = lazy_get_uleb128(&p);

        for (uint32_t j = count / 2; j > 0; j--) {
            uint32_t val = lazy_get_uleb128(&p);
            regs[val % TCG_TARGET_NB_FAULT_REGS] =
                val / TCG_TARGET_NB_FAULT_REGS;
        }
        if (count & 1) {
            lazy_get_recipe(&p, &recipe);
        } else {
            recipe = (LazyRecipe) { };
        }
        if (off < insn) {
            return;
        }
        if (off < end) {
            /*
             * If another insn of the operation faulted, the registers may
             * have changed since they were described.  Do not go on with
             * wrong guest state: the backend broke the promise it made in
             * tcg_target_qemu_ldst_fault_keeps_regs().
             */
            g_assert(off == insn);
            lazy_run_recipe(&recipe, env, host);
            for (int r = 0; r < TCG_TARGET_NB_FAULT_REGS; r++) {
                if (regs[r]) {
                    lazy_write(env, regs[r], host->reg[r]);
                }
            }
            return;
        }
        pos = end;
    }
}
#endif /* TCG_TARGET_HAS_INLINE_QEMU_LDST */

/* at the end of a basic block, we assume all temporaries are dead and
   all globals are stored at their canonical location. */
static void tcg_reg_alloc_bb_end(TCGContext *s, TCGRegSet allocated_regs)
{
    assert_carry_dead(s);
    for (int i = s->nb_globals; i < s->nb_temps; i++) {
        TCGTemp *ts = &s->temps[i];

        switch (ts->kind) {
        case TEMP_TB:
            temp_save(s, ts, allocated_regs);
            break;
        case TEMP_EBB:
            /* The liveness analysis already ensures that temps are dead.
               Keep an tcg_debug_assert for safety. */
            tcg_debug_assert(ts->val_type == TEMP_VAL_DEAD);
            break;
        case TEMP_CONST:
            /* Similarly, we should have freed any allocated register. */
            tcg_debug_assert(ts->val_type == TEMP_VAL_CONST);
            break;
        default:
            g_assert_not_reached();
        }
    }

    save_globals(s, allocated_regs);
}

/*
 * At a conditional branch, we assume all temporaries are dead unless
 * explicitly live-across-conditional-branch; all globals and local
 * temps are synced to their location.
 */
static void tcg_reg_alloc_cbranch(TCGContext *s, const TCGOp *op,
                                  TCGRegSet allocated_regs)
{
    assert_carry_dead(s);
    if (!op_is_loop_exit(op)) {
        sync_globals(s, allocated_regs);
    }

    for (int i = s->nb_globals; i < s->nb_temps; i++) {
        TCGTemp *ts = &s->temps[i];
        /*
         * The liveness analysis already ensures that temps are dead.
         * Keep tcg_debug_asserts for safety.
         */
        switch (ts->kind) {
        case TEMP_TB:
            tcg_debug_assert(ts->val_type != TEMP_VAL_REG || ts->mem_coherent);
            break;
        case TEMP_EBB:
        case TEMP_CONST:
            break;
        default:
            g_assert_not_reached();
        }
    }
}

#ifdef TCG_TARGET_HAS_loop_tb
static void tcg_reg_alloc_op(TCGContext *s, const TCGOp *op);

/*
 * The global that the output @ts of @op becomes a little later, possibly
 * after another operation or two on it, or NULL.
 */
static TCGTemp *tcg_loop_output_global(const TCGOp *op, TCGTemp *ts)
{
    enum { MAX_DISTANCE = 6 };

    for (int n = 0; n < MAX_DISTANCE && ts->kind == TEMP_EBB; n++) {
        const TCGOpDef *def;
        int in;

        op = QTAILQ_NEXT(op, link);
        if (!op || op->opc == INDEX_op_call) {
            return NULL;
        }
        def = &tcg_op_defs[op->opc];
        if (op->opc == INDEX_op_insn_start ||
            (def->flags & (TCG_OPF_BB_END | TCG_OPF_COND_BRANCH |
                           TCG_OPF_SIDE_EFFECTS))) {
            return NULL;
        }
        for (in = 0; in < def->nb_iargs; in++) {
            int i = def->nb_oargs + in;

            if (arg_temp(op->args[i]) == ts && (op->life & (DEAD_ARG << i))) {
                break;
            }
        }
        if (in < def->nb_iargs) {
            /* The last use: go on with what it computes. */
            if (def->nb_oargs != 1) {
                return NULL;
            }
            ts = arg_temp(op->args[0]);
        }
    }
    return ts->kind == TEMP_GLOBAL ? ts : NULL;
}

/*
 * In a loop, put a new value of a global where the loop starts with it, to
 * have fewer moves at the end.  Return -1 if that register is not free.
 */
static int tcg_loop_output_reg(TCGContext *s, const TCGOp *op, TCGTemp *ts,
                               TCGRegSet regs)
{
    TCGTemp *g = ts, *old;

    if (!s->loop_top) {
        return -1;
    }
    if (ts->kind != TEMP_GLOBAL) {
        g = tcg_loop_output_global(op, ts);
        if (!g) {
            return -1;
        }
    }
    for (int i = 0; i < s->nb_loop_regs; i++) {
        if (s->loop_regs[i].ts == g) {
            TCGReg reg = s->loop_regs[i].reg;

            old = s->reg_to_temp[reg];
            if (!tcg_regset_test_reg(regs, reg) || (old && old != g)) {
                return -1;
            }
            if (old && g != ts) {
                const TCGOp *next = QTAILQ_NEXT(op, link);

                if (next->opc != INDEX_op_mov ||
                    arg_temp(next->args[0]) != g) {
                    /* Something in between may need the old value. */
                    return -1;
                }
                /* The move is about to replace this value. */
                set_temp_val_nonreg(s, g, TEMP_VAL_DEAD);
            }
            return reg;
        }
    }
    return -1;
}

static void tcg_reg_alloc_loop_head(TCGContext *s)
{
    tcg_reg_alloc_bb_end(s, s->reserved_regs);
    for (int i = 0; i < s->nb_loop_regs; i++) {
        TCGTemp *ts = s->loop_regs[i].ts;

        temp_load(s, ts, tcg_target_available_regs[ts->type],
                  s->reserved_regs, 0);
        s->loop_regs[i].reg = ts->reg;
        if (s->loop_regs[i].dirty) {
            ts->mem_coherent = 0;
        }
    }
    for (int i = 0; i < s->nb_loop_regs; i++) {
        /* None was spilled for another. */
        tcg_debug_assert(s->loop_regs[i].ts->val_type == TEMP_VAL_REG);
    }
#ifdef TCG_TARGET_HAS_loop_turn_reg
    if (s->loop_turn_cmp) {
        /* The one that the register allocator would take last. */
        TCGReg turn = TCG_REG_ZERO;

        for (int i = 0; i < ARRAY_SIZE(tcg_target_reg_alloc_order); i++) {
            TCGReg reg = tcg_target_reg_alloc_order[i];

            if (tcg_regset_test_reg(tcg_target_available_regs[TCG_TYPE_I32],
                                    reg) &&
                !tcg_regset_test_reg(s->reserved_regs, reg) &&
                !s->reg_to_temp[reg]) {
                turn = reg;
            }
        }
        g_assert(turn != TCG_REG_ZERO);
        tcg_debug_assert(turn < TCG_TARGET_NB_FAULT_REGS);
        tcg_regset_set_reg(s->reserved_regs, turn);
        s->loop_turn_reg = turn;
        tcg_out_movi(s, TCG_TYPE_I32, turn, -1);
    }
#endif
    s->loop_top = s->code_ptr;
}

/* Before the branch that ends the loop. */
static void tcg_reg_alloc_loop_exit(TCGContext *s, TCGOp *op)
{
    for (int i = 0; i < s->nb_loop_regs; i++) {
        TCGTemp *ts = s->loop_regs[i].ts;

        if (ts->val_type == TEMP_VAL_CONST) {
            temp_load(s, ts, tcg_target_available_regs[ts->type],
                      s->reserved_regs, 0);
        }
    }
    s->loop_exit = arg_label(op->args[3]);
    op->args[3] = label_arg(gen_new_label());
    tcg_reg_alloc_op(s, op);

    for (int i = 0; i < s->nb_loop_regs; i++) {
        TCGTemp *ts = s->loop_regs[i].ts;

        s->loop_regs[i].save = ts->val_type == TEMP_VAL_REG &&
                               !ts->mem_coherent;
        s->loop_regs[i].save_reg = ts->reg;
    }
}

static void tcg_out_loop_save(TCGContext *s, const TCGTemp *ts, TCGReg reg)
{
    tcg_out_st(s, ts->type, reg, ts->mem_base->reg, ts->mem_offset);
}

static void tcg_reg_alloc_loop_back(TCGContext *s, const TCGOp *op)
{
    const TCGOp *next = QTAILQ_NEXT(op, link);
    bool again, moved;

    assert_carry_dead(s);

    /* Move all values to where they were at the start of the loop. */
    do {
        TCGTemp *blocked = NULL;

        again = moved = false;
        for (int i = 0; i < s->nb_loop_regs; i++) {
            TCGTemp *ts = s->loop_regs[i].ts;
            TCGReg reg = s->loop_regs[i].reg;

            if (ts->val_type == TEMP_VAL_REG && ts->reg == reg) {
                continue;
            }
            if (s->reg_to_temp[reg]) {
                blocked = s->reg_to_temp[reg];
                again = true;
                continue;
            }
            if (ts->val_type == TEMP_VAL_REG) {
                bool ok = tcg_out_mov(s, ts->type, reg, ts->reg);
                tcg_debug_assert(ok);
                set_temp_val_reg(s, ts, reg);
            } else {
                temp_load(s, ts, (TCGRegSet)1 << reg, s->reserved_regs, 0);
            }
            moved = true;
        }
        if (again && !moved) {
            /* A cycle: free one of the registers. */
            TCGRegSet set = tcg_target_available_regs[blocked->type] &
                            ~s->reserved_regs;

            for (int i = 0; i < s->nb_loop_regs; i++) {
                tcg_regset_reset_reg(set, s->loop_regs[i].reg);
            }
            for (int r = 0; r < TCG_TARGET_NB_REGS; r++) {
                if (s->reg_to_temp[r]) {
                    tcg_regset_reset_reg(set, r);
                }
            }
            if (set) {
                TCGReg reg = tcg_regset_first(set);
                bool ok = tcg_out_mov(s, blocked->type, reg, blocked->reg);
                tcg_debug_assert(ok);
                set_temp_val_reg(s, blocked, reg);
            } else {
                temp_sync(s, blocked, s->reserved_regs, 0, -1);
            }
        }
    } while (again);

#ifdef TCG_TARGET_HAS_loop_turn_reg
    tcg_out_loop_back(s, s->loop_top, offsetof(CPUState, neg.icount_decr.u32) -
                                      sizeof(CPUState),
                      s->loop_turn_cmp ? s->loop_turn_reg : TCG_REG_TMP0);
    if (s->loop_turn_cmp) {
        tcg_regset_reset_reg(s->reserved_regs, s->loop_turn_reg);
    }
#else
    tcg_out_loop_back(s, s->loop_top, offsetof(CPUState, neg.icount_decr.u32) -
                                      sizeof(CPUState));
#endif
    s->loop_top = NULL;

    /* A request to exit: as if at the start of the TB. */
    for (int i = 0; i < s->nb_loop_regs; i++) {
        if (s->loop_regs[i].dirty) {
            tcg_out_loop_save(s, s->loop_regs[i].ts, s->loop_regs[i].reg);
        }
    }
    tcg_out_br(s, s->loop_req);

    /* The end of the loop. */
    if (s->loop_exit) {
        const TCGOp *brcond = QTAILQ_PREV(op, link);

        tcg_out_label(s, arg_label(brcond->args[3]));
        for (int i = 0; i < s->nb_loop_regs; i++) {
            if (s->loop_regs[i].save) {
                tcg_out_loop_save(s, s->loop_regs[i].ts,
                                  s->loop_regs[i].save_reg);
            }
        }
        if (!next || next->opc != INDEX_op_set_label ||
            arg_label(next->args[0]) != s->loop_exit) {
            tcg_out_br(s, s->loop_exit);
        }
    }

    for (int i = 0; i < s->nb_loop_regs; i++) {
        set_temp_val_nonreg(s, s->loop_regs[i].ts, TEMP_VAL_MEM);
    }
    tcg_reg_alloc_bb_end(s, s->reserved_regs);
}
#endif

/*
 * Specialized code generation for INDEX_op_mov_* with a constant.
 */
static void tcg_reg_alloc_do_movi(TCGContext *s, TCGTemp *ots,
                                  tcg_target_ulong val, TCGLifeData arg_life,
                                  TCGRegSet preferred_regs)
{
    /* ENV should not be modified.  */
    tcg_debug_assert(!temp_readonly(ots));

    /* The movi is not explicitly generated here.  */
    set_temp_val_nonreg(s, ots, TEMP_VAL_CONST);
    ots->val = val;
    ots->mem_coherent = 0;
#ifdef TCG_TARGET_HAS_INLINE_QEMU_LDST
    s->lazy_const |= ots->kind == TEMP_GLOBAL;
#endif
    if (NEED_SYNC_ARG(0)) {
        temp_sync(s, ots, s->reserved_regs, preferred_regs, IS_DEAD_ARG(0));
    } else if (IS_DEAD_ARG(0)) {
        temp_dead(s, ots);
    }
}

/*
 * Specialized code generation for INDEX_op_mov_*.
 */
static void tcg_reg_alloc_mov(TCGContext *s, const TCGOp *op)
{
    const TCGLifeData arg_life = op->life;
    TCGRegSet allocated_regs, preferred_regs;
    TCGTemp *ts, *ots;
    TCGType otype, itype;
    TCGReg oreg, ireg;

    allocated_regs = s->reserved_regs;
    preferred_regs = output_pref(op, 0);
    ots = arg_temp(op->args[0]);
    ts = arg_temp(op->args[1]);

    /* ENV should not be modified.  */
    tcg_debug_assert(!temp_readonly(ots));

    /* Note that otype != itype for no-op truncation.  */
    otype = ots->type;
    itype = ts->type;

    if (ts->val_type == TEMP_VAL_CONST) {
        /* propagate constant or generate sti */
        tcg_target_ulong val = ts->val;
        if (IS_DEAD_ARG(1)) {
            temp_dead(s, ts);
        }
        tcg_reg_alloc_do_movi(s, ots, val, arg_life, preferred_regs);
        return;
    }

    /* If the source value is in memory we're going to be forced
       to have it in a register in order to perform the copy.  Copy
       the SOURCE value into its own register first, that way we
       don't have to reload SOURCE the next time it is used. */
    if (ts->val_type == TEMP_VAL_MEM) {
        temp_load(s, ts, tcg_target_available_regs[itype],
                  allocated_regs, preferred_regs);
    }
    tcg_debug_assert(ts->val_type == TEMP_VAL_REG);
    ireg = ts->reg;

    if (IS_DEAD_ARG(0)) {
        /* mov to a non-saved dead register makes no sense (even with
           liveness analysis disabled). */
        tcg_debug_assert(NEED_SYNC_ARG(0));
        if (!ots->mem_allocated) {
            temp_allocate_frame(s, ots);
        }
        tcg_out_st(s, otype, ireg, ots->mem_base->reg, ots->mem_offset);
        if (IS_DEAD_ARG(1)) {
            temp_dead(s, ts);
        }
        temp_dead(s, ots);
        return;
    }

    if (IS_DEAD_ARG(1) && ts->kind != TEMP_FIXED) {
        /*
         * The mov can be suppressed.  Kill input first, so that it
         * is unlinked from reg_to_temp, then set the output to the
         * reg that we saved from the input.
         */
        temp_dead(s, ts);
        oreg = ireg;
    } else {
        if (ots->val_type == TEMP_VAL_REG) {
            oreg = ots->reg;
        } else {
            /* Make sure to not spill the input register during allocation. */
            oreg = tcg_reg_alloc(s, tcg_target_available_regs[otype],
                                 allocated_regs | ((TCGRegSet)1 << ireg),
                                 preferred_regs, ots->indirect_base);
        }
        if (!tcg_out_mov(s, otype, oreg, ireg)) {
            /*
             * Cross register class move not supported.
             * Store the source register into the destination slot
             * and leave the destination temp as TEMP_VAL_MEM.
             */
            assert(!temp_readonly(ots));
            if (!ts->mem_allocated) {
                temp_allocate_frame(s, ots);
            }
            tcg_out_st(s, ts->type, ireg, ots->mem_base->reg, ots->mem_offset);
            set_temp_val_nonreg(s, ts, TEMP_VAL_MEM);
            ots->mem_coherent = 1;
            return;
        }
    }
    set_temp_val_reg(s, ots, oreg);
    ots->mem_coherent = 0;

    if (NEED_SYNC_ARG(0)) {
        temp_sync(s, ots, allocated_regs, 0, 0);
    }
}

/*
 * Specialized code generation for INDEX_op_dup_vec.
 */
static void tcg_reg_alloc_dup(TCGContext *s, const TCGOp *op)
{
    const TCGLifeData arg_life = op->life;
    TCGRegSet dup_out_regs, dup_in_regs;
    const TCGArgConstraint *dup_args_ct;
    TCGTemp *its, *ots;
    TCGType itype, vtype;
    unsigned vece;
    int lowpart_ofs;
    bool ok;

    ots = arg_temp(op->args[0]);
    its = arg_temp(op->args[1]);

    /* ENV should not be modified.  */
    tcg_debug_assert(!temp_readonly(ots));

    itype = its->type;
    vece = TCGOP_VECE(op);
    vtype = TCGOP_TYPE(op);

    if (its->val_type == TEMP_VAL_CONST) {
        /* Propagate constant via movi -> dupi.  */
        tcg_target_ulong val = dup_const(vece, its->val);
        if (IS_DEAD_ARG(1)) {
            temp_dead(s, its);
        }
        tcg_reg_alloc_do_movi(s, ots, val, arg_life, output_pref(op, 0));
        return;
    }

    dup_args_ct = opcode_args_ct(op);
    dup_out_regs = dup_args_ct[0].regs;
    dup_in_regs = dup_args_ct[1].regs;

    /* Allocate the output register now.  */
    if (ots->val_type != TEMP_VAL_REG) {
        TCGRegSet allocated_regs = s->reserved_regs;
        TCGReg oreg;

        if (!IS_DEAD_ARG(1) && its->val_type == TEMP_VAL_REG) {
            /* Make sure to not spill the input register. */
            tcg_regset_set_reg(allocated_regs, its->reg);
        }
        oreg = tcg_reg_alloc(s, dup_out_regs, allocated_regs,
                             output_pref(op, 0), ots->indirect_base);
        set_temp_val_reg(s, ots, oreg);
    }

    switch (its->val_type) {
    case TEMP_VAL_REG:
        /*
         * The dup constriaints must be broad, covering all possible VECE.
         * However, tcg_op_dup_vec() gets to see the VECE and we allow it
         * to fail, indicating that extra moves are required for that case.
         */
        if (tcg_regset_test_reg(dup_in_regs, its->reg)) {
            if (tcg_out_dup_vec(s, vtype, vece, ots->reg, its->reg)) {
                goto done;
            }
            /* Try again from memory or a vector input register.  */
        }
        if (!its->mem_coherent) {
            /*
             * The input register is not synced, and so an extra store
             * would be required to use memory.  Attempt an integer-vector
             * register move first.  We do not have a TCGRegSet for this.
             */
            if (tcg_out_mov(s, itype, ots->reg, its->reg)) {
                break;
            }
            /* Sync the temp back to its slot and load from there.  */
            temp_sync(s, its, s->reserved_regs, 0, 0);
        }
        /* fall through */

    case TEMP_VAL_MEM:
        lowpart_ofs = 0;
        if (HOST_BIG_ENDIAN) {
            lowpart_ofs = tcg_type_size(itype) - (1 << vece);
        }
        if (tcg_out_dupm_vec(s, vtype, vece, ots->reg, its->mem_base->reg,
                             its->mem_offset + lowpart_ofs)) {
            goto done;
        }
        /* Load the input into the destination vector register. */
        tcg_out_ld(s, itype, ots->reg, its->mem_base->reg, its->mem_offset);
        break;

    default:
        g_assert_not_reached();
    }

    /* We now have a vector input register, so dup must succeed. */
    ok = tcg_out_dup_vec(s, vtype, vece, ots->reg, ots->reg);
    tcg_debug_assert(ok);

 done:
    ots->mem_coherent = 0;
    if (IS_DEAD_ARG(1)) {
        temp_dead(s, its);
    }
    if (NEED_SYNC_ARG(0)) {
        temp_sync(s, ots, s->reserved_regs, 0, 0);
    }
    if (IS_DEAD_ARG(0)) {
        temp_dead(s, ots);
    }
}

/*
 * For each argument of each op in turn, find the op that reads the same
 * temp next, before anything writes it, within the basic block.
 */
static void tcg_find_next_uses(TCGContext *s)
{
    const uint32_t none = UINT32_MAX;
    size_t nargs = 0;
    uint32_t pos = 0, *nu;
    TCGOp *op;

    QTAILQ_FOREACH(op, &s->ops, link) {
        nargs += tcg_op_nr_temp_args(op);
        pos++;
    }
    for (int i = 0; i < s->nb_temps; i++) {
        s->temps[i].next_use = none;
    }
    nu = tcg_malloc(nargs * sizeof(*nu));
    s->next_uses = nu;
    nu += nargs;

    QTAILQ_FOREACH_REVERSE(op, &s->ops, link) {
        int n = tcg_op_nr_temp_args(op);
        int no = op->opc == INDEX_op_call ? TCGOP_CALLO(op)
                                          : tcg_op_defs[op->opc].nb_oargs;

        pos--;
        if (op->opc == INDEX_op_set_label ||
            (tcg_op_defs[op->opc].flags & TCG_OPF_BB_END)) {
            for (int i = 0; i < s->nb_temps; i++) {
                s->temps[i].next_use = none;
            }
        }
        nu -= n;
        for (int i = 0; i < n; i++) {
            TCGTemp *ts = arg_temp(op->args[i]);
            nu[i] = ts ? ts->next_use : none;
        }
        for (int i = 0; i < n; i++) {
            TCGTemp *ts = arg_temp(op->args[i]);
            if (ts) {
                ts->next_use = i < no ? none : pos;
            }
        }
    }
    tcg_debug_assert(nu == s->next_uses);
    s->op_pos = 0;
}

/* Update the next use of each temp that @op reads or writes. */
static void tcg_reg_note_uses(TCGContext *s, const TCGOp *op)
{
    int n = tcg_op_nr_temp_args(op);

    for (int i = 0; i < n; i++) {
        TCGTemp *ts = arg_temp(op->args[i]);
        if (ts) {
            ts->next_use = s->next_uses[i];
        }
    }
    s->next_uses += n;
    s->op_pos++;
}

/*
 * If the output must be in the register of the first input, that needs a copy
 * unless this is the last use of the input.  If instead it is the last use of
 * the second input, and the operation is commutative, swap them.
 */
static void prefer_dead_input(TCGOp *op)
{
    const TCGArgConstraint *args_ct;
    const TCGLifeData dead1 = DEAD_ARG << 1, dead2 = DEAD_ARG << 2;
    TCGArg arg;

    if ((op->life & (dead1 | dead2)) != dead2) {
        return;
    }
    switch (op->opc) {
    case INDEX_op_add:
    case INDEX_op_and:
    case INDEX_op_mul:
    case INDEX_op_or:
    case INDEX_op_xor:
        break;
    default:
        return;
    }
    args_ct = opcode_args_ct(op);
    if (!args_ct[1].ialias || temp_readonly(arg_temp(op->args[2]))) {
        return;
    }
    arg = op->args[1];
    op->args[1] = op->args[2];
    op->args[2] = arg;
    op->life ^= dead1 | dead2;
}

static void tcg_reg_alloc_op(TCGContext *s, const TCGOp *op)
{
    const TCGLifeData arg_life = op->life;
    const TCGOpDef * const def = &tcg_op_defs[op->opc];
    TCGRegSet i_allocated_regs;
    TCGRegSet o_allocated_regs;
    int i, k, nb_iargs, nb_oargs;
    TCGReg reg;
    TCGArg arg;
    const TCGArgConstraint *args_ct;
    const TCGArgConstraint *arg_ct;
    TCGTemp *ts;
    TCGArg new_args[TCG_MAX_OP_ARGS];
    int const_args[TCG_MAX_OP_ARGS];
    TCGCond op_cond;
#ifdef TCG_TARGET_HAS_INLINE_QEMU_LDST
    bool lazy_globals = false;
    uint32_t lazy_regs[TCG_TARGET_NB_FAULT_REGS];
    LazyRecipe lazy_recipe = { 0 };
#endif

    if (def->flags & TCG_OPF_CARRY_IN) {
        tcg_debug_assert(s->carry_live);
    }

    nb_oargs = def->nb_oargs;
    nb_iargs = def->nb_iargs;

    /* copy constants */
    memcpy(new_args + nb_oargs + nb_iargs,
           op->args + nb_oargs + nb_iargs,
           sizeof(TCGArg) * def->nb_cargs);

    i_allocated_regs = s->reserved_regs;
    o_allocated_regs = s->reserved_regs;

    switch (op->opc) {
    case INDEX_op_brcond:
        op_cond = op->args[2];
        break;
    case INDEX_op_setcond:
    case INDEX_op_negsetcond:
    case INDEX_op_cmp_vec:
        op_cond = op->args[3];
        break;
    case INDEX_op_movcond:
    case INDEX_op_cmpsel_vec:
        op_cond = op->args[5];
        break;
    default:
        /* No condition within opcode. */
        op_cond = TCG_COND_ALWAYS;
        break;
    }

    args_ct = opcode_args_ct(op);

    /* satisfy input constraints */
    for (k = 0; k < nb_iargs; k++) {
        TCGRegSet i_preferred_regs, i_required_regs;
        bool allocate_new_reg, copyto_new_reg;
        TCGTemp *ts2;
        int i1, i2;

        i = args_ct[nb_oargs + k].sort_index;
        arg = op->args[i];
        arg_ct = &args_ct[i];
        ts = arg_temp(arg);

        /*
         * Use an immediate rotate count also if a register holds the value:
         * the constraints for TCGOP_ROTL_IMM rely on that.
         */
        if (ts->val_type == TEMP_VAL_CONST ||
            (op->opc == INDEX_op_rotl && ts->kind == TEMP_CONST)) {
#ifdef TCG_REG_ZERO
            if (ts->val == 0 && (arg_ct->ct & TCG_CT_REG_ZERO)) {
                /* Hardware zero register: indicate register via non-const. */
                const_args[i] = 0;
                new_args[i] = TCG_REG_ZERO;
                continue;
            }
#endif

            int64_t val = ts->val;
            TCGType val_type = ts->type;

#ifdef TCG_TARGET_I32_ZERO_EXTENDED
            /*
             * fold_inputs_pass lets 64-bit operations use a 32-bit temp for
             * its zero-extension, but the value is sign-extended here.
             */
            if (val_type == TCG_TYPE_I32 && TCGOP_TYPE(op) == TCG_TYPE_I64) {
                val_type = TCG_TYPE_I64;
                val = (uint32_t)val;
            }
#endif
            if (tcg_target_const_match(val, arg_ct->ct, val_type,
                                       op_cond, TCGOP_VECE(op))) {
                /* constant is OK for instruction */
                const_args[i] = 1;
                new_args[i] = val;
                continue;
            }
        }

        reg = ts->reg;
        i_preferred_regs = 0;
        i_required_regs = arg_ct->regs;
        allocate_new_reg = false;
        copyto_new_reg = false;

        switch (arg_ct->pair) {
        case 0: /* not paired */
            if (arg_ct->ialias) {
                i_preferred_regs = output_pref(op, arg_ct->alias_index);

                /*
                 * If the input is readonly, then it cannot also be an
                 * output and aliased to itself.  If the input is not
                 * dead after the instruction, we must allocate a new
                 * register and move it.
                 */
                if (temp_readonly(ts) || !IS_DEAD_ARG(i)
                    || args_ct[arg_ct->alias_index].newreg) {
                    allocate_new_reg = true;
                } else if (ts->val_type == TEMP_VAL_REG) {
                    /*
                     * Check if the current register has already been
                     * allocated for another input.
                     */
                    allocate_new_reg =
                        tcg_regset_test_reg(i_allocated_regs, reg);
                }
            }
            if (!allocate_new_reg) {
                temp_load(s, ts, i_required_regs, i_allocated_regs,
                          i_preferred_regs);
                reg = ts->reg;
                allocate_new_reg = !tcg_regset_test_reg(i_required_regs, reg);
            }
            if (allocate_new_reg) {
                /*
                 * Allocate a new register matching the constraint
                 * and move the temporary register into it.
                 */
                temp_load(s, ts, tcg_target_available_regs[ts->type],
                          i_allocated_regs, 0);
                reg = tcg_reg_alloc(s, i_required_regs, i_allocated_regs,
                                    i_preferred_regs, ts->indirect_base);
                copyto_new_reg = true;
            }
            break;

        case 1:
            /* First of an input pair; if i1 == i2, the second is an output. */
            i1 = i;
            i2 = arg_ct->pair_index;
            ts2 = i1 != i2 ? arg_temp(op->args[i2]) : NULL;

            /*
             * It is easier to default to allocating a new pair
             * and to identify a few cases where it's not required.
             */
            if (arg_ct->ialias) {
                i_preferred_regs = output_pref(op, arg_ct->alias_index);
                if (IS_DEAD_ARG(i1) &&
                    IS_DEAD_ARG(i2) &&
                    !temp_readonly(ts) &&
                    ts->val_type == TEMP_VAL_REG &&
                    ts->reg < TCG_TARGET_NB_REGS - 1 &&
                    tcg_regset_test_reg(i_required_regs, reg) &&
                    !tcg_regset_test_reg(i_allocated_regs, reg) &&
                    !tcg_regset_test_reg(i_allocated_regs, reg + 1) &&
                    (ts2
                     ? ts2->val_type == TEMP_VAL_REG &&
                       ts2->reg == reg + 1 &&
                       !temp_readonly(ts2)
                     : s->reg_to_temp[reg + 1] == NULL)) {
                    break;
                }
            } else {
                /* Without aliasing, the pair must also be an input. */
                tcg_debug_assert(ts2);
                if (ts->val_type == TEMP_VAL_REG &&
                    ts2->val_type == TEMP_VAL_REG &&
                    ts2->reg == reg + 1 &&
                    tcg_regset_test_reg(i_required_regs, reg)) {
                    break;
                }
            }
            reg = tcg_reg_alloc_pair(s, i_required_regs, i_allocated_regs,
                                     0, ts->indirect_base);
            goto do_pair;

        case 2: /* pair second */
            reg = new_args[arg_ct->pair_index] + 1;
            goto do_pair;

        case 3: /* ialias with second output, no first input */
            tcg_debug_assert(arg_ct->ialias);
            i_preferred_regs = output_pref(op, arg_ct->alias_index);

            if (IS_DEAD_ARG(i) &&
                !temp_readonly(ts) &&
                ts->val_type == TEMP_VAL_REG &&
                reg > 0 &&
                s->reg_to_temp[reg - 1] == NULL &&
                tcg_regset_test_reg(i_required_regs, reg) &&
                !tcg_regset_test_reg(i_allocated_regs, reg) &&
                !tcg_regset_test_reg(i_allocated_regs, reg - 1)) {
                tcg_regset_set_reg(i_allocated_regs, reg - 1);
                break;
            }
            reg = tcg_reg_alloc_pair(s, i_required_regs >> 1,
                                     i_allocated_regs, 0,
                                     ts->indirect_base);
            tcg_regset_set_reg(i_allocated_regs, reg);
            reg += 1;
            goto do_pair;

        do_pair:
            /*
             * If an aliased input is not dead after the instruction,
             * we must allocate a new register and move it.
             */
            if (arg_ct->ialias && (!IS_DEAD_ARG(i) || temp_readonly(ts))) {
                TCGRegSet t_allocated_regs = i_allocated_regs;

                /*
                 * Because of the alias, and the continued life, make sure
                 * that the temp is somewhere *other* than the reg pair,
                 * and we get a copy in reg.
                 */
                tcg_regset_set_reg(t_allocated_regs, reg);
                tcg_regset_set_reg(t_allocated_regs, reg + 1);
                if (ts->val_type == TEMP_VAL_REG && ts->reg == reg) {
                    /* If ts was already in reg, copy it somewhere else. */
                    TCGReg nr;
                    bool ok;

                    tcg_debug_assert(ts->kind != TEMP_FIXED);
                    nr = tcg_reg_alloc(s, tcg_target_available_regs[ts->type],
                                       t_allocated_regs, 0, ts->indirect_base);
                    ok = tcg_out_mov(s, ts->type, nr, reg);
                    tcg_debug_assert(ok);

                    set_temp_val_reg(s, ts, nr);
                } else {
                    temp_load(s, ts, tcg_target_available_regs[ts->type],
                              t_allocated_regs, 0);
                    copyto_new_reg = true;
                }
            } else {
                /* Preferably allocate to reg, otherwise copy. */
                i_required_regs = (TCGRegSet)1 << reg;
                temp_load(s, ts, i_required_regs, i_allocated_regs,
                          i_preferred_regs);
                copyto_new_reg = ts->reg != reg;
            }
            break;

        default:
            g_assert_not_reached();
        }

        if (copyto_new_reg) {
            if (!tcg_out_mov(s, ts->type, reg, ts->reg)) {
                /*
                 * Cross register class move not supported.  Sync the
                 * temp back to its slot and load from there.
                 */
                temp_sync(s, ts, i_allocated_regs, 0, 0);
                tcg_out_ld(s, ts->type, reg,
                           ts->mem_base->reg, ts->mem_offset);
            }
        }
        new_args[i] = reg;
        const_args[i] = 0;
        tcg_regset_set_reg(i_allocated_regs, reg);
    }

    /* mark dead temporaries and free the associated registers */
    for (i = nb_oargs; i < nb_oargs + nb_iargs; i++) {
        if (IS_DEAD_ARG(i)) {
            temp_dead(s, arg_temp(op->args[i]));
        }
    }

    if (def->flags & TCG_OPF_COND_BRANCH) {
        tcg_reg_alloc_cbranch(s, op, i_allocated_regs);
    } else if (def->flags & TCG_OPF_BB_END) {
        tcg_reg_alloc_bb_end(s, i_allocated_regs);
    } else {
        if (op_call_clobber(s, op, def)) {
            assert_carry_dead(s);
            /* XXX: permit generic clobber register list ? */
            for (i = 0; i < TCG_TARGET_NB_REGS; i++) {
                if (tcg_regset_test_reg(tcg_target_call_clobber_regs, i)) {
                    tcg_reg_free(s, i, i_allocated_regs);
                }
            }
        }
        if (def->flags & TCG_OPF_SIDE_EFFECTS) {
            /* sync globals if the op has side effects and might trigger
               an exception. */
            if (!op_lazy_globals(s, op, def)) {
                sync_globals(s, i_allocated_regs);
            }
#ifdef TCG_TARGET_HAS_INLINE_QEMU_LDST
            else {
                lazy_globals = true;
                tcg_find_lazy_globals(s, i_allocated_regs, lazy_regs);
                tcg_find_recipe(s, op, &lazy_recipe);
            }
#endif
        }

        /* satisfy the output constraints */
        for (k = 0; k < nb_oargs; k++) {
            i = args_ct[k].sort_index;
            arg = op->args[i];
            arg_ct = &args_ct[i];
            ts = arg_temp(arg);

            /* ENV should not be modified.  */
            tcg_debug_assert(!temp_readonly(ts));

            switch (arg_ct->pair) {
            case 0: /* not paired */
                if (arg_ct->oalias && !const_args[arg_ct->alias_index]) {
                    reg = new_args[arg_ct->alias_index];
                    break;
                }
#ifdef TCG_TARGET_HAS_loop_tb
                /* A load that faults does not change its output. */
                if (!lazy_globals || op->opc == INDEX_op_qemu_ld) {
                    int home = tcg_loop_output_reg(s, op, ts, arg_ct->regs &
                        ~(o_allocated_regs | s->reserved_regs |
                          (arg_ct->newreg ? i_allocated_regs : 0)));

                    if (home >= 0) {
                        reg = home;
                        break;
                    }
                }
#endif
                if (arg_ct->newreg) {
                    reg = tcg_reg_alloc(s, arg_ct->regs,
                                        i_allocated_regs | o_allocated_regs,
                                        output_pref(op, k), ts->indirect_base);
                } else {
                    reg = tcg_reg_alloc(s, arg_ct->regs, o_allocated_regs,
                                        output_pref(op, k), ts->indirect_base);
                }
                break;

            case 1: /* first of pair */
                if (arg_ct->oalias) {
                    reg = new_args[arg_ct->alias_index];
                } else if (arg_ct->newreg) {
                    reg = tcg_reg_alloc_pair(s, arg_ct->regs,
                                             i_allocated_regs | o_allocated_regs,
                                             output_pref(op, k),
                                             ts->indirect_base);
                } else {
                    reg = tcg_reg_alloc_pair(s, arg_ct->regs, o_allocated_regs,
                                             output_pref(op, k),
                                             ts->indirect_base);
                }
                break;

            case 2: /* second of pair */
                if (arg_ct->oalias) {
                    reg = new_args[arg_ct->alias_index];
                } else {
                    reg = new_args[arg_ct->pair_index] + 1;
                }
                break;

            case 3: /* first of pair, aliasing with a second input */
                tcg_debug_assert(!arg_ct->newreg);
                reg = new_args[arg_ct->pair_index] - 1;
                break;

            default:
                g_assert_not_reached();
            }
            tcg_regset_set_reg(o_allocated_regs, reg);
            set_temp_val_reg(s, ts, reg);
            ts->mem_coherent = 0;
            new_args[i] = reg;
        }
    }

    /* emit instruction */
    TCGType type = TCGOP_TYPE(op);
    switch (op->opc) {
    case INDEX_op_addc1o:
        tcg_out_set_carry(s);
        /* fall through */
    case INDEX_op_add:
    case INDEX_op_addcio:
    case INDEX_op_addco:
    case INDEX_op_and:
    case INDEX_op_andc:
    case INDEX_op_clz:
    case INDEX_op_ctz:
    case INDEX_op_divs:
    case INDEX_op_divu:
    case INDEX_op_eqv:
    case INDEX_op_mul:
    case INDEX_op_mulsh:
    case INDEX_op_muluh:
    case INDEX_op_nand:
    case INDEX_op_nor:
    case INDEX_op_or:
    case INDEX_op_orc:
    case INDEX_op_rems:
    case INDEX_op_remu:
    case INDEX_op_rotl:
    case INDEX_op_rotr:
    case INDEX_op_sar:
    case INDEX_op_shl:
    case INDEX_op_shr:
    case INDEX_op_smax:
    case INDEX_op_smin:
    case INDEX_op_umax:
    case INDEX_op_umin:
    case INDEX_op_xor:
        {
            const TCGOutOpBinary *out =
                container_of(all_outop[op->opc], TCGOutOpBinary, base);

            /* Constants should never appear in the first source operand. */
            tcg_debug_assert(!const_args[1]);
            if (const_args[2]) {
                out->out_rri(s, type, new_args[0], new_args[1], new_args[2]);
            } else {
                out->out_rrr(s, type, new_args[0], new_args[1], new_args[2]);
            }
        }
        break;

    case INDEX_op_sub:
        {
            const TCGOutOpSubtract *out = &outop_sub;

            /*
             * Constants should never appear in the second source operand.
             * These are folded to add with negative constant.
             */
            tcg_debug_assert(!const_args[2]);
            if (const_args[1]) {
                out->out_rir(s, type, new_args[0], new_args[1], new_args[2]);
            } else {
                out->out_rrr(s, type, new_args[0], new_args[1], new_args[2]);
            }
        }
        break;

    case INDEX_op_subb1o:
        tcg_out_set_borrow(s);
        /* fall through */
    case INDEX_op_addci:
    case INDEX_op_subbi:
    case INDEX_op_subbio:
    case INDEX_op_subbo:
        {
            const TCGOutOpAddSubCarry *out =
                container_of(all_outop[op->opc], TCGOutOpAddSubCarry, base);

            if (op->opc == INDEX_op_addci && !TCG_TARGET_ADDCI_KEEPS_CARRY &&
                (TCGOP_FLAGS(op) & TCGOP_ADDCI_KEEPS_CARRY)) {
                /*
                 * Both inputs are 0, though maybe in registers.  Only this
                 * form leaves the carry equal to the output.
                 */
                out->out_rii(s, type, new_args[0], 0, 0);
            } else if (const_args[2]) {
                if (const_args[1]) {
                    out->out_rii(s, type, new_args[0],
                                 new_args[1], new_args[2]);
                } else {
                    out->out_rri(s, type, new_args[0],
                                 new_args[1], new_args[2]);
                }
            } else if (const_args[1]) {
                out->out_rir(s, type, new_args[0], new_args[1], new_args[2]);
            } else {
                out->out_rrr(s, type, new_args[0], new_args[1], new_args[2]);
            }
        }
        break;

    case INDEX_op_bswap64:
    case INDEX_op_ext_i32_i64:
    case INDEX_op_extu_i32_i64:
    case INDEX_op_extrl_i64_i32:
    case INDEX_op_extrh_i64_i32:
    case INDEX_op_ctpop:
    case INDEX_op_neg:
    case INDEX_op_not:
    case INDEX_op_revbit8:
    case INDEX_op_revbit64:
        {
            const TCGOutOpUnary *out =
                container_of(all_outop[op->opc], TCGOutOpUnary, base);

            /* Constants should have been folded. */
            tcg_debug_assert(!const_args[1]);
            out->out_rr(s, type, new_args[0], new_args[1]);
        }
        break;

    case INDEX_op_bswap16:
    case INDEX_op_bswap32:
    case INDEX_op_revbit32:
        {
            const TCGOutOpBswap *out =
                container_of(all_outop[op->opc], TCGOutOpBswap, base);

            tcg_debug_assert(!const_args[1]);
            out->out_rr(s, type, new_args[0], new_args[1], new_args[2]);
        }
        break;

    case INDEX_op_deposit:
        {
            const TCGOutOpDeposit *out = &outop_deposit;

            if (const_args[2]) {
                tcg_debug_assert(!const_args[1]);
                out->out_rri(s, type, new_args[0], new_args[1],
                             new_args[2], new_args[3], new_args[4]);
            } else if (const_args[1]) {
                tcg_debug_assert(new_args[1] == 0);
                tcg_debug_assert(!const_args[2]);
                out->out_rzr(s, type, new_args[0], new_args[2],
                             new_args[3], new_args[4]);
            } else {
                out->out_rrr(s, type, new_args[0], new_args[1],
                             new_args[2], new_args[3], new_args[4]);
            }
        }
        break;

    case INDEX_op_divs2:
    case INDEX_op_divu2:
        {
            const TCGOutOpDivRem *out =
                container_of(all_outop[op->opc], TCGOutOpDivRem, base);

            /* Only used by x86 and s390x, which use matching constraints. */
            tcg_debug_assert(new_args[0] == new_args[2]);
            tcg_debug_assert(new_args[1] == new_args[3]);
            tcg_debug_assert(!const_args[4]);
            out->out_rr01r(s, type, new_args[0], new_args[1], new_args[4]);
        }
        break;

    case INDEX_op_extract:
    case INDEX_op_sextract:
        {
            const TCGOutOpExtract *out =
                container_of(all_outop[op->opc], TCGOutOpExtract, base);

            tcg_debug_assert(!const_args[1]);
            out->out_rr(s, type, new_args[0], new_args[1],
                        new_args[2], new_args[3]);
        }
        break;

    case INDEX_op_extract2:
        {
            const TCGOutOpExtract2 *out = &outop_extract2;

            tcg_debug_assert(!const_args[1]);
            tcg_debug_assert(!const_args[2]);
            out->out_rrr(s, type, new_args[0], new_args[1],
                         new_args[2], new_args[3]);
        }
        break;

    case INDEX_op_ld8u:
    case INDEX_op_ld8s:
    case INDEX_op_ld16u:
    case INDEX_op_ld16s:
    case INDEX_op_ld32u:
    case INDEX_op_ld32s:
    case INDEX_op_ld:
        {
            const TCGOutOpLoad *out =
                container_of(all_outop[op->opc], TCGOutOpLoad, base);

            tcg_debug_assert(!const_args[1]);
            out->out(s, type, new_args[0], new_args[1], new_args[2]);
        }
        break;

    case INDEX_op_muls2:
    case INDEX_op_mulu2:
        {
            const TCGOutOpMul2 *out =
                container_of(all_outop[op->opc], TCGOutOpMul2, base);

            tcg_debug_assert(!const_args[2]);
            tcg_debug_assert(!const_args[3]);
            out->out_rrrr(s, type, new_args[0], new_args[1],
                          new_args[2], new_args[3]);
        }
        break;

    case INDEX_op_st32:
        /* Use tcg_op_st w/ I32. */
        type = TCG_TYPE_I32;
        /* fall through */
    case INDEX_op_st:
    case INDEX_op_st8:
    case INDEX_op_st16:
        {
            const TCGOutOpStore *out =
                container_of(all_outop[op->opc], TCGOutOpStore, base);

            if (const_args[0]) {
                out->out_i(s, type, new_args[0], new_args[1], new_args[2]);
            } else {
                out->out_r(s, type, new_args[0], new_args[1], new_args[2]);
            }
        }
        break;

    case INDEX_op_qemu_ld:
    case INDEX_op_qemu_st:
        {
            const TCGOutOpQemuLdSt *out =
                container_of(all_outop[op->opc], TCGOutOpQemuLdSt, base);

            /* See fold_ldst_offset_pass. */
            s->qemu_ldst_ofs = sextract64(new_args[2], 32, 32);
#ifdef TCG_TARGET_HAS_INLINE_QEMU_LDST
            s->lazy_insn = tcg_current_code_size(s);
#endif
            out->out(s, type, new_args[0], new_args[1], new_args[2]);
        }
        break;

#ifdef TCG_TARGET_HAS_alu_sh
    case INDEX_op_alu_sh:
        outop_alu_sh.out(s, type, new_args[0], new_args[1], new_args[2],
                         new_args[3] >> 16, (new_args[3] >> 8) & 0xff,
                         new_args[3] & 0xff);
        break;
#endif

#ifdef TCG_TARGET_HAS_madd
    case INDEX_op_madd:
        outop_madd.out(s, type, new_args[0], new_args[1],
                       new_args[2], new_args[3]);
        break;
#endif

#ifdef TCG_TARGET_HAS_sub_flags
    case INDEX_op_sub_c:
        outop_sub_c.out(s, type, new_args[0], new_args[1], 0, false,
                        new_args[2], new_args[3], const_args[3]);
        break;
    case INDEX_op_sub_cv:
        outop_sub_cv.out(s, type, new_args[0], new_args[1], new_args[2], true,
                         new_args[3], new_args[4], const_args[4]);
        break;
#endif

#ifdef TCG_TARGET_HAS_qemu_cmpxchg_op
    case INDEX_op_qemu_cmpxchg:
        s->qemu_ldst_ofs = 0;
        outop_qemu_cmpxchg.out(s, type, new_args[0], new_args[1],
                               new_args[2], new_args[3], new_args[4]);
        break;
#endif

#ifdef TCG_TARGET_HAS_qemu_xadd_op
    case INDEX_op_qemu_xadd:
        s->qemu_ldst_ofs = 0;
        outop_qemu_xadd.out(s, type, new_args[0], new_args[1],
                            new_args[2], new_args[3]);
        break;
#endif

    case INDEX_op_qemu_ld2:
    case INDEX_op_qemu_st2:
        {
            const TCGOutOpQemuLdSt2 *out =
                container_of(all_outop[op->opc], TCGOutOpQemuLdSt2, base);

            s->qemu_ldst_ofs = 0;
            out->out(s, type, new_args[0], new_args[1],
                     new_args[2], new_args[3]);
        }
        break;

    case INDEX_op_brcond:
        {
            const TCGOutOpBrcond *out = &outop_brcond;
            TCGCond cond = new_args[2];
            TCGLabel *label = arg_label(new_args[3]);

            tcg_debug_assert(!const_args[0]);
            if (const_args[1]) {
                out->out_ri(s, type, cond, new_args[0], new_args[1], label);
            } else {
                out->out_rr(s, type, cond, new_args[0], new_args[1], label);
            }
        }
        break;

    case INDEX_op_movcond:
        {
            const TCGOutOpMovcond *out = &outop_movcond;
            TCGCond cond = new_args[5];

            tcg_debug_assert(!const_args[1]);
            out->out(s, type, cond, new_args[0],
                     new_args[1], new_args[2], const_args[2],
                     new_args[3], const_args[3],
                     new_args[4], const_args[4]);
        }
        break;

    case INDEX_op_setcond:
    case INDEX_op_negsetcond:
        {
            const TCGOutOpSetcond *out =
                container_of(all_outop[op->opc], TCGOutOpSetcond, base);
            TCGCond cond = new_args[3];

            tcg_debug_assert(!const_args[1]);
            if (const_args[2]) {
                out->out_rri(s, type, cond,
                             new_args[0], new_args[1], new_args[2]);
            } else {
                out->out_rrr(s, type, cond,
                             new_args[0], new_args[1], new_args[2]);
            }
        }
        break;

    case INDEX_op_lea:
        {
            const TCGOutOpLea *out = &outop_lea;
            int sh = new_args[3];
            tcg_target_long imm = new_args[4];

            tcg_debug_assert(!const_args[1]);
            tcg_debug_assert(!const_args[2]);
            tcg_debug_assert(TCG_TARGET_lea_sh_valid(type, sh));
            tcg_debug_assert(TCG_TARGET_lea_imm_valid(type, imm));

            out->out(s, type, new_args[0], new_args[1], new_args[2], sh, imm);
        }
        break;

    case INDEX_op_goto_ptr:
        tcg_debug_assert(!const_args[0]);
        tcg_out_goto_ptr(s, new_args[0]);
        break;

    default:
        tcg_debug_assert(def->flags & TCG_OPF_VECTOR);
        tcg_out_vec_op(s, op->opc, type - TCG_TYPE_V64,
                       TCGOP_VECE(op), new_args, const_args);
        break;
    }

    if (def->flags & TCG_OPF_CARRY_IN) {
        s->carry_live = (op->opc == INDEX_op_addci &&
                         (TCGOP_FLAGS(op) & TCGOP_ADDCI_KEEPS_CARRY));
    }
    if (def->flags & TCG_OPF_CARRY_OUT) {
        s->carry_live = true;
    }

    /* move the outputs in the correct register if needed */
    for(i = 0; i < nb_oargs; i++) {
        ts = arg_temp(op->args[i]);

        /* ENV should not be modified.  */
        tcg_debug_assert(!temp_readonly(ts));

        if (NEED_SYNC_ARG(i)) {
            temp_sync(s, ts, o_allocated_regs, 0, IS_DEAD_ARG(i));
        } else if (IS_DEAD_ARG(i)) {
            temp_dead(s, ts);
        }
    }

#ifdef TCG_TARGET_HAS_INLINE_QEMU_LDST
    if (lazy_globals) {
        tcg_record_lazy_globals(s, s->lazy_insn, tcg_current_code_size(s),
                                lazy_regs, &lazy_recipe);
        if (op->fault_recipe &&
            s->fault_recipes[op->fault_recipe - 1].carry_dies) {
            s->carry_live = false;
        }
    }
#endif
}

static void load_arg_reg(TCGContext *s, TCGReg reg, TCGTemp *ts,
                         TCGRegSet allocated_regs)
{
    if (ts->val_type == TEMP_VAL_REG) {
        if (ts->reg != reg) {
            tcg_reg_free(s, reg, allocated_regs);
            if (!tcg_out_mov(s, ts->type, reg, ts->reg)) {
                /*
                 * Cross register class move not supported.  Sync the
                 * temp back to its slot and load from there.
                 */
                temp_sync(s, ts, allocated_regs, 0, 0);
                tcg_out_ld(s, ts->type, reg,
                           ts->mem_base->reg, ts->mem_offset);
            }
        }
    } else {
        TCGRegSet arg_set = 0;

        tcg_reg_free(s, reg, allocated_regs);
        tcg_regset_set_reg(arg_set, reg);
        temp_load(s, ts, arg_set, allocated_regs, 0);
    }
}

static void load_arg_stk(TCGContext *s, unsigned arg_slot, TCGTemp *ts,
                         TCGRegSet allocated_regs)
{
    /*
     * When the destination is on the stack, load up the temp and store.
     * If there are many call-saved registers, the temp might live to
     * see another use; otherwise it'll be discarded.
     */
    temp_load(s, ts, tcg_target_available_regs[ts->type], allocated_regs, 0);
    tcg_out_st(s, ts->type, ts->reg, TCG_REG_CALL_STACK,
               arg_slot_stk_ofs(arg_slot));
}

static void load_arg_normal(TCGContext *s, const TCGCallArgumentLoc *l,
                            TCGTemp *ts, TCGRegSet *allocated_regs)
{
    if (arg_slot_reg_p(l->arg_slot)) {
        TCGReg reg = tcg_target_call_iarg_regs[l->arg_slot];
        load_arg_reg(s, reg, ts, *allocated_regs);
        tcg_regset_set_reg(*allocated_regs, reg);
    } else {
        load_arg_stk(s, l->arg_slot, ts, *allocated_regs);
    }
}

static void load_arg_ref(TCGContext *s, unsigned arg_slot, TCGReg ref_base,
                         intptr_t ref_off, TCGRegSet *allocated_regs)
{
    TCGReg reg;

    if (arg_slot_reg_p(arg_slot)) {
        reg = tcg_target_call_iarg_regs[arg_slot];
        tcg_reg_free(s, reg, *allocated_regs);
        tcg_out_addi_ptr(s, reg, ref_base, ref_off);
        tcg_regset_set_reg(*allocated_regs, reg);
    } else {
        reg = tcg_reg_alloc(s, tcg_target_available_regs[TCG_TYPE_PTR],
                            *allocated_regs, 0, false);
        tcg_out_addi_ptr(s, reg, ref_base, ref_off);
        tcg_out_st(s, TCG_TYPE_PTR, reg, TCG_REG_CALL_STACK,
                   arg_slot_stk_ofs(arg_slot));
    }
}

static void tcg_reg_alloc_call(TCGContext *s, TCGOp *op)
{
    const int nb_oargs = TCGOP_CALLO(op);
    const int nb_iargs = TCGOP_CALLI(op);
    const TCGLifeData arg_life = op->life;
    const TCGHelperInfo *info = tcg_call_info(op);
    TCGRegSet allocated_regs = s->reserved_regs;
    int i;

    /*
     * Move inputs into place in reverse order,
     * so that we place stacked arguments first.
     */
    for (i = nb_iargs - 1; i >= 0; --i) {
        const TCGCallArgumentLoc *loc = &info->in[i];
        TCGTemp *ts = arg_temp(op->args[nb_oargs + i]);

        switch (loc->kind) {
        case TCG_CALL_ARG_NORMAL:
        case TCG_CALL_ARG_EXTEND_U:
        case TCG_CALL_ARG_EXTEND_S:
            load_arg_normal(s, loc, ts, &allocated_regs);
            break;
        case TCG_CALL_ARG_BY_REF:
            load_arg_stk(s, loc->ref_slot, ts, allocated_regs);
            load_arg_ref(s, loc->arg_slot, TCG_REG_CALL_STACK,
                         arg_slot_stk_ofs(loc->ref_slot),
                         &allocated_regs);
            break;
        case TCG_CALL_ARG_BY_REF_N:
            load_arg_stk(s, loc->ref_slot, ts, allocated_regs);
            break;
        default:
            g_assert_not_reached();
        }
    }

    /* Mark dead temporaries and free the associated registers.  */
    for (i = nb_oargs; i < nb_iargs + nb_oargs; i++) {
        if (IS_DEAD_ARG(i)) {
            temp_dead(s, arg_temp(op->args[i]));
        }
    }

    /* Clobber call registers.  */
    for (i = 0; i < TCG_TARGET_NB_REGS; i++) {
        if (tcg_regset_test_reg(tcg_target_call_clobber_regs, i)) {
            tcg_reg_free(s, i, allocated_regs);
        }
    }

    /*
     * Save globals if they might be written by the helper,
     * sync them if they might be read.
     */
    if (info->flags & TCG_CALL_NO_READ_GLOBALS) {
        /* Nothing to do */
    } else if (info->flags & TCG_CALL_NO_WRITE_GLOBALS) {
        sync_globals(s, allocated_regs);
    } else {
        save_globals(s, allocated_regs);
    }

    /*
     * If the ABI passes a pointer to the returned struct as the first
     * argument, load that now.  Pass a pointer to the output home slot.
     */
    if (info->out_kind == TCG_CALL_RET_BY_REF) {
        TCGTemp *ts = arg_temp(op->args[0]);

        if (!ts->mem_allocated) {
            temp_allocate_frame(s, ts);
        }
        load_arg_ref(s, 0, ts->mem_base->reg, ts->mem_offset, &allocated_regs);
    }

    tcg_out_call(s, tcg_call_func(op), info);

    /* Assign output registers and emit moves if needed.  */
    switch (info->out_kind) {
    case TCG_CALL_RET_NORMAL:
        for (i = 0; i < nb_oargs; i++) {
            TCGTemp *ts = arg_temp(op->args[i]);
            TCGReg reg = tcg_target_call_oarg_reg(TCG_CALL_RET_NORMAL, i);

            /* ENV should not be modified.  */
            tcg_debug_assert(!temp_readonly(ts));

#ifdef TCG_TARGET_I32_ZERO_EXTENDED
            if (ts->type == TCG_TYPE_I32) {
                /* The C ABI does not say what the high half is. */
                tcg_out_ext32u(s, reg, reg);
            }
#endif
            set_temp_val_reg(s, ts, reg);
            ts->mem_coherent = 0;
        }
        break;

    case TCG_CALL_RET_BY_VEC:
        {
            TCGTemp *ts = arg_temp(op->args[0]);

            tcg_debug_assert(ts->base_type == TCG_TYPE_I128);
            tcg_debug_assert(ts->temp_subindex == 0);
            if (!ts->mem_allocated) {
                temp_allocate_frame(s, ts);
            }
            tcg_out_st(s, TCG_TYPE_V128,
                       tcg_target_call_oarg_reg(TCG_CALL_RET_BY_VEC, 0),
                       ts->mem_base->reg, ts->mem_offset);
        }
        /* fall through to mark all parts in memory */

    case TCG_CALL_RET_BY_REF:
        /* The callee has performed a write through the reference. */
        for (i = 0; i < nb_oargs; i++) {
            TCGTemp *ts = arg_temp(op->args[i]);
            ts->val_type = TEMP_VAL_MEM;
        }
        break;

    default:
        g_assert_not_reached();
    }

    /* Flush or discard output registers as needed. */
    for (i = 0; i < nb_oargs; i++) {
        TCGTemp *ts = arg_temp(op->args[i]);
        if (NEED_SYNC_ARG(i)) {
            temp_sync(s, ts, s->reserved_regs, 0, IS_DEAD_ARG(i));
        } else if (IS_DEAD_ARG(i)) {
            temp_dead(s, ts);
        }
    }
}

/**
 * atom_and_align_for_opc:
 * @s: tcg context
 * @opc: memory operation code
 * @host_atom: MO_ATOM_{IFALIGN,WITHIN16,SUBALIGN} for host operations
 * @allow_two_ops: true if we are prepared to issue two operations
 *
 * Return the alignment and atomicity to use for the inline fast path
 * for the given memory operation.  The alignment may be larger than
 * that specified in @opc, and the correct alignment will be diagnosed
 * by the slow path helper.
 *
 * If @allow_two_ops, the host is prepared to test for 2x alignment,
 * and issue two loads or stores for subalignment.
 */
static TCGAtomAlign atom_and_align_for_opc(TCGContext *s, MemOp opc,
                                           MemOp host_atom, bool allow_two_ops)
{
    MemOp align = memop_alignment_bits(opc);
    MemOp size = opc & MO_SIZE;
    MemOp half = size ? size - 1 : 0;
    MemOp atom = opc & MO_ATOM_MASK;
    MemOp atmax;

    switch (atom) {
    case MO_ATOM_NONE:
        /* The operation requires no specific atomicity. */
        atmax = MO_8;
        break;

    case MO_ATOM_IFALIGN:
        atmax = size;
        break;

    case MO_ATOM_IFALIGN_PAIR:
        atmax = half;
        break;

    case MO_ATOM_WITHIN16:
        atmax = size;
        if (size == MO_128) {
            /* Misalignment implies !within16, and therefore no atomicity. */
        } else if (host_atom != MO_ATOM_WITHIN16) {
            /* The host does not implement within16, so require alignment. */
            align = MAX(align, size);
        }
        break;

    case MO_ATOM_WITHIN16_PAIR:
        atmax = size;
        /*
         * Misalignment implies !within16, and therefore half atomicity.
         * Any host prepared for two operations can implement this with
         * half alignment.
         */
        if (host_atom != MO_ATOM_WITHIN16 && allow_two_ops) {
            align = MAX(align, half);
        }
        break;

    case MO_ATOM_SUBALIGN:
        atmax = size;
        if (host_atom != MO_ATOM_SUBALIGN) {
            /* If unaligned but not odd, there are subobjects up to half. */
            if (allow_two_ops) {
                align = MAX(align, half);
            } else {
                align = MAX(align, size);
            }
        }
        break;

    default:
        g_assert_not_reached();
    }

    return (TCGAtomAlign){ .atom = atmax, .align = align };
}

/*
 * Similarly for qemu_ld/st slow path helpers.
 * We must re-implement tcg_gen_callN and tcg_reg_alloc_call simultaneously,
 * using only the provided backend tcg_out_* functions.
 */

static int tcg_out_helper_stk_ofs(TCGType type, unsigned slot)
{
    int ofs = arg_slot_stk_ofs(slot);

    /*
     * Each stack slot is TCG_TARGET_LONG_BITS.  If the host does not
     * require extension to uint64_t, adjust the address for uint32_t.
     */
    if (HOST_BIG_ENDIAN && type == TCG_TYPE_I32) {
        ofs += 4;
    }
    return ofs;
}

static void tcg_out_helper_load_slots(TCGContext *s,
                                      unsigned nmov, TCGMovExtend *mov,
                                      const TCGLdstHelperParam *parm)
{
    unsigned i;
    TCGReg dst3;

    /*
     * Start from the end, storing to the stack first.
     * This frees those registers, so we need not consider overlap.
     */
    for (i = nmov; i-- > 0; ) {
        unsigned slot = mov[i].dst;

        if (arg_slot_reg_p(slot)) {
            goto found_reg;
        }

        TCGReg src = mov[i].src;
        TCGType dst_type = mov[i].dst_type;
        MemOp dst_mo = dst_type == TCG_TYPE_I32 ? MO_32 : MO_64;

        /* The argument is going onto the stack; extend into scratch. */
        if ((mov[i].src_ext & MO_SIZE) != dst_mo) {
            tcg_debug_assert(parm->ntmp != 0);
            mov[i].dst = src = parm->tmp[0];
            tcg_out_movext1(s, &mov[i]);
        }

        tcg_out_st(s, dst_type, src, TCG_REG_CALL_STACK,
                   tcg_out_helper_stk_ofs(dst_type, slot));
    }
    return;

 found_reg:
    /*
     * The remaining arguments are in registers.
     * Convert slot numbers to argument registers.
     */
    nmov = i + 1;
    for (i = 0; i < nmov; ++i) {
        mov[i].dst = tcg_target_call_iarg_regs[mov[i].dst];
    }

    switch (nmov) {
    case 4:
        /* The backend must have provided enough temps for the worst case. */
        tcg_debug_assert(parm->ntmp >= 2);

        dst3 = mov[3].dst;
        for (unsigned j = 0; j < 3; ++j) {
            if (dst3 == mov[j].src) {
                /*
                 * Conflict. Copy the source to a temporary, perform the
                 * remaining moves, then the extension from our scratch
                 * on the way out.
                 */
                TCGReg scratch = parm->tmp[1];

                tcg_out_mov(s, mov[3].src_type, scratch, mov[3].src);
                tcg_out_movext3(s, mov, mov + 1, mov + 2, parm->tmp[0]);
                tcg_out_movext1_new_src(s, &mov[3], scratch);
                break;
            }
        }

        /* No conflicts: perform this move and continue. */
        tcg_out_movext1(s, &mov[3]);
        /* fall through */

    case 3:
        tcg_out_movext3(s, mov, mov + 1, mov + 2,
                        parm->ntmp ? parm->tmp[0] : -1);
        break;
    case 2:
        tcg_out_movext2(s, mov, mov + 1,
                        parm->ntmp ? parm->tmp[0] : -1);
        break;
    case 1:
        tcg_out_movext1(s, mov);
        break;
    default:
        g_assert_not_reached();
    }
}

static void tcg_out_helper_load_imm(TCGContext *s, unsigned slot,
                                    TCGType type, tcg_target_long imm,
                                    const TCGLdstHelperParam *parm)
{
    if (arg_slot_reg_p(slot)) {
        tcg_out_movi(s, type, tcg_target_call_iarg_regs[slot], imm);
    } else {
        int ofs = tcg_out_helper_stk_ofs(type, slot);
        if (!tcg_out_sti(s, type, imm, TCG_REG_CALL_STACK, ofs)) {
            tcg_debug_assert(parm->ntmp != 0);
            tcg_out_movi(s, type, parm->tmp[0], imm);
            tcg_out_st(s, type, parm->tmp[0], TCG_REG_CALL_STACK, ofs);
        }
    }
}

static void tcg_out_helper_load_common_args(TCGContext *s,
                                            const TCGLabelQemuLdst *ldst,
                                            const TCGLdstHelperParam *parm,
                                            const TCGHelperInfo *info,
                                            unsigned next_arg)
{
    TCGMovExtend ptr_mov = {
        .dst_type = TCG_TYPE_PTR,
        .src_type = TCG_TYPE_PTR,
        .src_ext = sizeof(void *) == 4 ? MO_32 : MO_64
    };
    const TCGCallArgumentLoc *loc = &info->in[0];
    TCGType type;
    unsigned slot;
    tcg_target_ulong imm;

    /*
     * Handle env, which is always first.
     */
    ptr_mov.dst = loc->arg_slot;
    ptr_mov.src = TCG_AREG0;
    tcg_out_helper_load_slots(s, 1, &ptr_mov, parm);

    /*
     * Handle oi.
     */
    imm = ldst->oi;
    loc = &info->in[next_arg];
    type = TCG_TYPE_I32;
    switch (loc->kind) {
    case TCG_CALL_ARG_NORMAL:
        break;
    case TCG_CALL_ARG_EXTEND_U:
    case TCG_CALL_ARG_EXTEND_S:
        /* No extension required for MemOpIdx. */
        tcg_debug_assert(imm <= INT32_MAX);
        type = TCG_TYPE_REG;
        break;
    default:
        g_assert_not_reached();
    }
    tcg_out_helper_load_imm(s, loc->arg_slot, type, imm, parm);
    next_arg++;

    /*
     * Handle ra.
     */
    loc = &info->in[next_arg];
    slot = loc->arg_slot;
    if (parm->ra_gen) {
        int arg_reg = -1;
        TCGReg ra_reg;

        if (arg_slot_reg_p(slot)) {
            arg_reg = tcg_target_call_iarg_regs[slot];
        }
        ra_reg = parm->ra_gen(s, ldst, arg_reg);

        ptr_mov.dst = slot;
        ptr_mov.src = ra_reg;
        tcg_out_helper_load_slots(s, 1, &ptr_mov, parm);
    } else {
        imm = (uintptr_t)ldst->raddr;
        tcg_out_helper_load_imm(s, slot, TCG_TYPE_PTR, imm, parm);
    }
}

static unsigned tcg_out_helper_add_mov(TCGMovExtend *mov,
                                       const TCGCallArgumentLoc *loc,
                                       TCGType dst_type, TCGType src_type,
                                       TCGReg lo, TCGReg hi)
{
    MemOp reg_mo;

    if (dst_type <= TCG_TYPE_REG) {
        MemOp src_ext;

        switch (loc->kind) {
        case TCG_CALL_ARG_NORMAL:
            src_ext = src_type == TCG_TYPE_I32 ? MO_32 : MO_64;
            break;
        case TCG_CALL_ARG_EXTEND_U:
            dst_type = TCG_TYPE_REG;
            src_ext = MO_UL;
            break;
        case TCG_CALL_ARG_EXTEND_S:
            dst_type = TCG_TYPE_REG;
            src_ext = MO_SL;
            break;
        default:
            g_assert_not_reached();
        }

        mov[0].dst = loc->arg_slot;
        mov[0].dst_type = dst_type;
        mov[0].src = lo;
        mov[0].src_type = src_type;
        mov[0].src_ext = src_ext;
        return 1;
    }

    assert(dst_type == TCG_TYPE_I128);
    reg_mo = MO_64;

    mov[0].dst = loc[HOST_BIG_ENDIAN].arg_slot;
    mov[0].src = lo;
    mov[0].dst_type = TCG_TYPE_REG;
    mov[0].src_type = TCG_TYPE_REG;
    mov[0].src_ext = reg_mo;

    mov[1].dst = loc[!HOST_BIG_ENDIAN].arg_slot;
    mov[1].src = hi;
    mov[1].dst_type = TCG_TYPE_REG;
    mov[1].src_type = TCG_TYPE_REG;
    mov[1].src_ext = reg_mo;

    return 2;
}

static void tcg_out_ld_helper_args(TCGContext *s, const TCGLabelQemuLdst *ldst,
                                   const TCGLdstHelperParam *parm)
{
    const TCGHelperInfo *info;
    const TCGCallArgumentLoc *loc;
    TCGMovExtend mov[2];
    unsigned next_arg, nmov;
    MemOp mop = get_memop(ldst->oi);

    switch (mop & MO_SIZE) {
    case MO_8:
    case MO_16:
    case MO_32:
        info = &info_helper_ld32_mmu;
        break;
    case MO_64:
        info = &info_helper_ld64_mmu;
        break;
    case MO_128:
        info = &info_helper_ld128_mmu;
        break;
    default:
        g_assert_not_reached();
    }

    /* Defer env argument. */
    next_arg = 1;

    loc = &info->in[next_arg];
    nmov = tcg_out_helper_add_mov(mov, loc, TCG_TYPE_I64, s->addr_type,
                                  ldst->addr_reg, -1);
    tcg_out_helper_load_slots(s, nmov, mov, parm);
    next_arg += nmov;

    switch (info->out_kind) {
    case TCG_CALL_RET_NORMAL:
    case TCG_CALL_RET_BY_VEC:
        break;
    case TCG_CALL_RET_BY_REF:
        /*
         * The return reference is in the first argument slot.
         * We need memory in which to return: re-use the top of stack.
         */
        {
            int ofs_slot0 = TCG_TARGET_CALL_STACK_OFFSET;

            if (arg_slot_reg_p(0)) {
                tcg_out_addi_ptr(s, tcg_target_call_iarg_regs[0],
                                 TCG_REG_CALL_STACK, ofs_slot0);
            } else {
                tcg_debug_assert(parm->ntmp != 0);
                tcg_out_addi_ptr(s, parm->tmp[0],
                                 TCG_REG_CALL_STACK, ofs_slot0);
                tcg_out_st(s, TCG_TYPE_PTR, parm->tmp[0],
                           TCG_REG_CALL_STACK, ofs_slot0);
            }
        }
        break;
    default:
        g_assert_not_reached();
    }

    tcg_out_helper_load_common_args(s, ldst, parm, info, next_arg);
}

static void tcg_out_ld_helper_ret(TCGContext *s, const TCGLabelQemuLdst *ldst,
                                  bool load_sign,
                                  const TCGLdstHelperParam *parm)
{
    MemOp mop = get_memop(ldst->oi);
    TCGMovExtend mov[2];
    int ofs_slot0;

    switch (ldst->type) {
    case TCG_TYPE_I32:
    case TCG_TYPE_I64:
        mov[0].dst = ldst->datalo_reg;
        mov[0].src = tcg_target_call_oarg_reg(TCG_CALL_RET_NORMAL, 0);
        mov[0].dst_type = ldst->type;
        mov[0].src_type = TCG_TYPE_REG;

        /*
         * If load_sign, then we allowed the helper to perform the
         * appropriate sign extension to tcg_target_ulong, and all
         * we need now is a plain move.
         *
         * If they do not, then we expect the relevant extension
         * instruction to be no more expensive than a move, and
         * we thus save the icache etc by only using one of two
         * helper functions.
         */
        if (load_sign || !(mop & MO_SIGN)) {
            if (ldst->type == TCG_TYPE_I32) {
                mov[0].src_ext = MO_32;
            } else {
                mov[0].src_ext = MO_64;
            }
        } else {
            mov[0].src_ext = mop & MO_SSIZE;
        }
        tcg_out_movext1(s, mov);
        return;

    case TCG_TYPE_I128:
        ofs_slot0 = TCG_TARGET_CALL_STACK_OFFSET;
        switch (TCG_TARGET_CALL_RET_I128) {
        case TCG_CALL_RET_NORMAL:
            break;
        case TCG_CALL_RET_BY_VEC:
            tcg_out_st(s, TCG_TYPE_V128,
                       tcg_target_call_oarg_reg(TCG_CALL_RET_BY_VEC, 0),
                       TCG_REG_CALL_STACK, ofs_slot0);
            /* fall through */
        case TCG_CALL_RET_BY_REF:
            tcg_out_ld(s, TCG_TYPE_I64, ldst->datalo_reg,
                       TCG_REG_CALL_STACK, ofs_slot0 + 8 * HOST_BIG_ENDIAN);
            tcg_out_ld(s, TCG_TYPE_I64, ldst->datahi_reg,
                       TCG_REG_CALL_STACK, ofs_slot0 + 8 * !HOST_BIG_ENDIAN);
            return;
        default:
            g_assert_not_reached();
        }
        break;

    default:
        g_assert_not_reached();
    }

    mov[0].dst = ldst->datalo_reg;
    mov[0].src =
        tcg_target_call_oarg_reg(TCG_CALL_RET_NORMAL, HOST_BIG_ENDIAN);
    mov[0].dst_type = TCG_TYPE_REG;
    mov[0].src_type = TCG_TYPE_REG;
    mov[0].src_ext = MO_64;

    mov[1].dst = ldst->datahi_reg;
    mov[1].src =
        tcg_target_call_oarg_reg(TCG_CALL_RET_NORMAL, !HOST_BIG_ENDIAN);
    mov[1].dst_type = TCG_TYPE_REG;
    mov[1].src_type = TCG_TYPE_REG;
    mov[1].src_ext = MO_64;

    tcg_out_movext2(s, mov, mov + 1, parm->ntmp ? parm->tmp[0] : -1);
}

static void tcg_out_st_helper_args(TCGContext *s, const TCGLabelQemuLdst *ldst,
                                   const TCGLdstHelperParam *parm)
{
    const TCGHelperInfo *info;
    const TCGCallArgumentLoc *loc;
    TCGMovExtend mov[4];
    TCGType data_type;
    unsigned next_arg, nmov, n;
    MemOp mop = get_memop(ldst->oi);

    switch (mop & MO_SIZE) {
    case MO_8:
    case MO_16:
    case MO_32:
        info = &info_helper_st32_mmu;
        data_type = TCG_TYPE_I32;
        break;
    case MO_64:
        info = &info_helper_st64_mmu;
        data_type = TCG_TYPE_I64;
        break;
    case MO_128:
        info = &info_helper_st128_mmu;
        data_type = TCG_TYPE_I128;
        break;
    default:
        g_assert_not_reached();
    }

    /* Defer env argument. */
    next_arg = 1;
    nmov = 0;

    /* Handle addr argument. */
    loc = &info->in[next_arg];
    tcg_debug_assert(s->addr_type <= TCG_TYPE_REG);
    n = tcg_out_helper_add_mov(mov, loc, TCG_TYPE_I64, s->addr_type,
                               ldst->addr_reg, -1);
    next_arg += n;
    nmov += n;

    /* Handle data argument. */
    loc = &info->in[next_arg];
    switch (loc->kind) {
    case TCG_CALL_ARG_NORMAL:
    case TCG_CALL_ARG_EXTEND_U:
    case TCG_CALL_ARG_EXTEND_S:
        n = tcg_out_helper_add_mov(mov + nmov, loc, data_type, ldst->type,
                                   ldst->datalo_reg, ldst->datahi_reg);
        next_arg += n;
        nmov += n;
        tcg_out_helper_load_slots(s, nmov, mov, parm);
        break;

    case TCG_CALL_ARG_BY_REF:
        tcg_debug_assert(data_type == TCG_TYPE_I128);
        tcg_out_st(s, TCG_TYPE_I64,
                   HOST_BIG_ENDIAN ? ldst->datahi_reg : ldst->datalo_reg,
                   TCG_REG_CALL_STACK, arg_slot_stk_ofs(loc[0].ref_slot));
        tcg_out_st(s, TCG_TYPE_I64,
                   HOST_BIG_ENDIAN ? ldst->datalo_reg : ldst->datahi_reg,
                   TCG_REG_CALL_STACK, arg_slot_stk_ofs(loc[1].ref_slot));

        tcg_out_helper_load_slots(s, nmov, mov, parm);

        if (arg_slot_reg_p(loc->arg_slot)) {
            tcg_out_addi_ptr(s, tcg_target_call_iarg_regs[loc->arg_slot],
                             TCG_REG_CALL_STACK,
                             arg_slot_stk_ofs(loc->ref_slot));
        } else {
            tcg_debug_assert(parm->ntmp != 0);
            tcg_out_addi_ptr(s, parm->tmp[0], TCG_REG_CALL_STACK,
                             arg_slot_stk_ofs(loc->ref_slot));
            tcg_out_st(s, TCG_TYPE_PTR, parm->tmp[0],
                       TCG_REG_CALL_STACK, arg_slot_stk_ofs(loc->arg_slot));
        }
        next_arg += 2;
        break;

    default:
        g_assert_not_reached();
    }

    tcg_out_helper_load_common_args(s, ldst, parm, info, next_arg);
}

int tcg_gen_code(TCGContext *s, TranslationBlock *tb, uint64_t pc_start)
{
    bool ca_changes;
    int i, num_insns;
    TCGOp *op;

    if (unlikely(qemu_loglevel_mask(CPU_LOG_TB_OP)
                 && qemu_log_in_addr_range(pc_start))) {
        FILE *logfile = qemu_log_trylock();
        if (logfile) {
            fprintf(logfile, "OP:\n");
            tcg_dump_ops(s, logfile, false);
            fprintf(logfile, "\n");
            qemu_log_unlock(logfile);
        }
    }

#ifdef CONFIG_DEBUG_TCG
    /* Ensure all labels referenced have been emitted.  */
    {
        TCGLabel *l;
        bool error = false;

        QSIMPLEQ_FOREACH(l, &s->labels, next) {
            if (unlikely(!l->present) && !QSIMPLEQ_EMPTY(&l->branches)) {
                qemu_log_mask(CPU_LOG_TB_OP,
                              "$L%d referenced but not present.\n", l->id);
                error = true;
            }
        }
        assert(!error);
    }
#endif

    /* Do not reuse any EBB that may be allocated within the TB. */
    tcg_temp_ebb_reset_freed(s);

    tcg_optimize(s);

    dead_store_pass(s);
    fold_ldst_offset_pass(s);
    xor_rotate_pass(s);
    or_rotate_pass(s);
    low_half_pass(s);
    extract_from_shifts_pass(s);
    rotl_imm_pass(s);
    carry_from_add_pass(s);
    fold_inputs_pass(s);
    guest_slot_pass(s);
    reachable_code_pass(s);
    loop_pass(s);
    liveness_pass_0(s);
    liveness_pass_1(s);
    ca_changes = mul_pair_pass(s);
    s->fault_recipes = NULL;
    s->nb_fault_recipes = 0;
    if (s->has_addci) {
        ca_changes |= xor_at_fault_pass(s);
        ca_changes |= reuse_carry_pass(s);
        ca_changes |= add_carry_pass(s);
        ca_changes |= carry_at_fault_pass(s);
    }
    ca_changes |= sub_flags_pass(s);
    if (ca_changes) {
        liveness_pass_1(s);
    }
    if (s->has_extrl) {
        extrl_low_only_pass(s);
    }

    if (s->nb_indirects > 0) {
        if (unlikely(qemu_loglevel_mask(CPU_LOG_TB_OP_IND)
                     && qemu_log_in_addr_range(pc_start))) {
            FILE *logfile = qemu_log_trylock();
            if (logfile) {
                fprintf(logfile, "OP before indirect lowering:\n");
                tcg_dump_ops(s, logfile, false);
                fprintf(logfile, "\n");
                qemu_log_unlock(logfile);
            }
        }

        /* Replace indirect temps with direct temps.  */
        if (liveness_pass_2(s)) {
            /* If changes were made, re-run liveness.  */
            liveness_pass_1(s);
        }
    }

    if (unlikely(qemu_loglevel_mask(CPU_LOG_TB_OP_OPT)
                 && qemu_log_in_addr_range(pc_start))) {
        FILE *logfile = qemu_log_trylock();
        if (logfile) {
            fprintf(logfile, "OP after optimization and liveness analysis:\n");
            tcg_dump_ops(s, logfile, true);
            fprintf(logfile, "\n");
            qemu_log_unlock(logfile);
        }
    }

    /* Initialize goto_tb jump offsets. */
    tb->jmp_reset_offset[0] = TB_JMP_OFFSET_INVALID;
    tb->jmp_reset_offset[1] = TB_JMP_OFFSET_INVALID;
    tb->jmp_insn_offset[0] = TB_JMP_OFFSET_INVALID;
    tb->jmp_insn_offset[1] = TB_JMP_OFFSET_INVALID;

    tcg_reg_alloc_start(s);

    /*
     * Reset the buffer pointers when restarting after overflow.
     * TODO: Move this into translate-all.c with the rest of the
     * buffer management.  Having only this done here is confusing.
     */
    s->code_buf = tcg_splitwx_to_rw(tb->tc.ptr);
    s->code_ptr = s->code_buf;
    s->data_gen_ptr = NULL;

    QSIMPLEQ_INIT(&s->ldst_labels);
    s->pool_labels = NULL;

    s->gen_insn_data =
        tcg_malloc(sizeof(uint64_t) * s->gen_tb->icount * INSN_START_WORDS);

    tcg_out_tb_start(s);

#ifdef TCG_TARGET_HAS_INLINE_QEMU_LDST
    if (tcg_lazy_globals) {
        if (!s->lazy_data) {
            s->lazy_data = g_byte_array_new();
        }
        g_byte_array_set_size(s->lazy_data, 0);
        memset(s->lazy_regs, 0, sizeof(s->lazy_regs));
        s->lazy_end = 0;
        s->lazy_count = 0;
        s->lazy_const = false;
    }
#endif

    num_insns = -1;
    s->carry_live = false;
    tcg_find_next_uses(s);
    s->setcond_cf_ptr = NULL;
    QTAILQ_FOREACH(op, &s->ops, link) {
        TCGOpcode opc = op->opc;

        tcg_reg_note_uses(s, op);

        switch (opc) {
        case INDEX_op_extrl_i64_i32:
            /*
             * If TCG_TYPE_I32 is represented in some canonical form,
             * e.g. zero or sign-extended, then emit as a unary op.
             * Otherwise we can treat this as a plain move.
             * If the output dies, treat this as a plain move, because
             * this will be implemented with a store.
             */
            if (TCG_TARGET_HAS_extr_i64_i32) {
                TCGLifeData arg_life = op->life;
                if (!IS_DEAD_ARG(0) &&
                    !(TCGOP_FLAGS(op) & TCGOP_EXTRL_LOW_ONLY)) {
                    goto do_default;
                }
            }
            /* fall through */
        case INDEX_op_mov:
        case INDEX_op_mov_vec:
            tcg_reg_alloc_mov(s, op);
            break;
        case INDEX_op_dup_vec:
            tcg_reg_alloc_dup(s, op);
            break;
        case INDEX_op_insn_start:
            assert_carry_dead_or_reused(s);
            if (num_insns >= 0) {
                size_t off = tcg_current_code_size(s);
                s->gen_insn_end_off[num_insns] = off;
                /* Assert that we do not overflow our stored offset.  */
                assert(s->gen_insn_end_off[num_insns] == off);
            }
            num_insns++;
            for (i = 0; i < INSN_START_WORDS; ++i) {
                s->gen_insn_data[num_insns * INSN_START_WORDS + i] =
                    tcg_get_insn_start_param(op, i);
            }
            break;
        case INDEX_op_discard:
            temp_dead(s, arg_temp(op->args[0]));
            break;
        case INDEX_op_set_label:
            tcg_reg_alloc_bb_end(s, s->reserved_regs);
            tcg_out_label(s, arg_label(op->args[0]));
            break;
        case INDEX_op_call:
            assert_carry_dead(s);
            tcg_reg_alloc_call(s, op);
            break;
        case INDEX_op_exit_tb:
            tcg_out_exit_tb(s, op->args[0]);
            break;
        case INDEX_op_goto_tb:
            tcg_out_goto_tb(s, op->args[0]);
            break;
        case INDEX_op_br:
            tcg_out_br(s, arg_label(op->args[0]));
            break;
        case INDEX_op_mb:
            tcg_out_mb(s, op->args[0]);
            break;
#ifdef TCG_TARGET_HAS_loop_tb
        case INDEX_op_loop_head:
            tcg_reg_alloc_loop_head(s);
            break;
        case INDEX_op_loop_back:
            tcg_reg_alloc_loop_back(s, op);
            break;
        case INDEX_op_brcond:
            if (op_is_loop_exit(op)) {
                tcg_reg_alloc_loop_exit(s, op);
                break;
            }
            goto do_default;
#endif
        default:
        do_default:
            /* Sanity check that we've not introduced any unhandled opcodes. */
            tcg_debug_assert(tcg_op_supported(opc, TCGOP_TYPE(op),
                                              TCGOP_FLAGS(op)));
            /* Note: in order to speed up the code, it would be much
               faster to have specialized register allocator functions for
               some common argument patterns */
            prefer_dead_input(op);
            tcg_reg_alloc_op(s, op);
            break;
        }
        /* Test for (pending) buffer overflow.  The assumption is that any
           one operation beginning below the high water mark cannot overrun
           the buffer completely.  Thus we can test for overflow after
           generating code without having to check during generation.  */
        if (unlikely((void *)s->code_ptr > s->code_gen_highwater)) {
            return -1;
        }
        /* Test for TB overflow, as seen by gen_insn_end_off.  */
        if (unlikely(tcg_current_code_size(s) > UINT16_MAX)) {
            return -2;
        }
    }
    assert_carry_dead(s);

    tcg_debug_assert(num_insns + 1 == s->gen_tb->icount);
    s->gen_insn_end_off[num_insns] = tcg_current_code_size(s);

    /* Generate TB finalization at the end of block */
    i = tcg_out_ldst_finalize(s);
    if (i < 0) {
        return i;
    }
    i = tcg_out_pool_finalize(s);
    if (i < 0) {
        return i;
    }
    if (!tcg_resolve_relocs(s)) {
        return -2;
    }

#ifndef CONFIG_TCG_INTERPRETER
    /* flush instruction cache */
    flush_idcache_range((uintptr_t)tcg_splitwx_to_rx(s->code_buf),
                        (uintptr_t)s->code_buf,
                        tcg_ptr_byte_diff(s->code_ptr, s->code_buf));
#endif

    return tcg_current_code_size(s);
}

#ifdef ELF_HOST_MACHINE
/* In order to use this feature, the backend needs to do three things:

   (1) Define ELF_HOST_MACHINE to indicate both what value to
       put into the ELF image and to indicate support for the feature.

   (2) Define tcg_register_jit.  This should create a buffer containing
       the contents of a .debug_frame section that describes the post-
       prologue unwind info for the tcg machine.

   (3) Call tcg_register_jit_int, with the constructed .debug_frame.
*/

/* Begin GDB interface.  THE FOLLOWING MUST MATCH GDB DOCS.  */
typedef enum {
    JIT_NOACTION = 0,
    JIT_REGISTER_FN,
    JIT_UNREGISTER_FN
} jit_actions_t;

struct jit_code_entry {
    struct jit_code_entry *next_entry;
    struct jit_code_entry *prev_entry;
    const void *symfile_addr;
    uint64_t symfile_size;
};

struct jit_descriptor {
    uint32_t version;
    uint32_t action_flag;
    struct jit_code_entry *relevant_entry;
    struct jit_code_entry *first_entry;
};

void __jit_debug_register_code(void) __attribute__((noinline));
void __jit_debug_register_code(void)
{
    asm("");
}

/* Must statically initialize the version, because GDB may check
   the version before we can set it.  */
struct jit_descriptor __jit_debug_descriptor = { 1, 0, 0, 0 };

/* End GDB interface.  */

static int find_string(const char *strtab, const char *str)
{
    const char *p = strtab + 1;

    while (1) {
        if (strcmp(p, str) == 0) {
            return p - strtab;
        }
        p += strlen(p) + 1;
    }
}

static void tcg_register_jit_int(const void *buf_ptr, size_t buf_size,
                                 const void *debug_frame,
                                 size_t debug_frame_size)
{
    struct __attribute__((packed)) DebugInfo {
        uint32_t  len;
        uint16_t  version;
        uint32_t  abbrev;
        uint8_t   ptr_size;
        uint8_t   cu_die;
        uint16_t  cu_lang;
        uintptr_t cu_low_pc;
        uintptr_t cu_high_pc;
        uint8_t   fn_die;
        char      fn_name[16];
        uintptr_t fn_low_pc;
        uintptr_t fn_high_pc;
        uint8_t   cu_eoc;
    };

    struct ElfImage {
        ElfW(Ehdr) ehdr;
        ElfW(Phdr) phdr;
        ElfW(Shdr) shdr[7];
        ElfW(Sym)  sym[2];
        struct DebugInfo di;
        uint8_t    da[24];
        char       str[80];
    };

    struct ElfImage *img;

    static const struct ElfImage img_template = {
        .ehdr = {
            .e_ident[EI_MAG0] = ELFMAG0,
            .e_ident[EI_MAG1] = ELFMAG1,
            .e_ident[EI_MAG2] = ELFMAG2,
            .e_ident[EI_MAG3] = ELFMAG3,
            .e_ident[EI_CLASS] = ELF_CLASS,
            .e_ident[EI_DATA] = ELF_DATA,
            .e_ident[EI_VERSION] = EV_CURRENT,
            .e_type = ET_EXEC,
            .e_machine = ELF_HOST_MACHINE,
            .e_version = EV_CURRENT,
            .e_phoff = offsetof(struct ElfImage, phdr),
            .e_shoff = offsetof(struct ElfImage, shdr),
            .e_ehsize = sizeof(ElfW(Shdr)),
            .e_phentsize = sizeof(ElfW(Phdr)),
            .e_phnum = 1,
            .e_shentsize = sizeof(ElfW(Shdr)),
            .e_shnum = ARRAY_SIZE(img->shdr),
            .e_shstrndx = ARRAY_SIZE(img->shdr) - 1,
#ifdef ELF_HOST_FLAGS
            .e_flags = ELF_HOST_FLAGS,
#endif
#ifdef ELF_OSABI
            .e_ident[EI_OSABI] = ELF_OSABI,
#endif
        },
        .phdr = {
            .p_type = PT_LOAD,
            .p_flags = PF_X,
        },
        .shdr = {
            [0] = { .sh_type = SHT_NULL },
            /* Trick: The contents of code_gen_buffer are not present in
               this fake ELF file; that got allocated elsewhere.  Therefore
               we mark .text as SHT_NOBITS (similar to .bss) so that readers
               will not look for contents.  We can record any address.  */
            [1] = { /* .text */
                .sh_type = SHT_NOBITS,
                .sh_flags = SHF_EXECINSTR | SHF_ALLOC,
            },
            [2] = { /* .debug_info */
                .sh_type = SHT_PROGBITS,
                .sh_offset = offsetof(struct ElfImage, di),
                .sh_size = sizeof(struct DebugInfo),
            },
            [3] = { /* .debug_abbrev */
                .sh_type = SHT_PROGBITS,
                .sh_offset = offsetof(struct ElfImage, da),
                .sh_size = sizeof(img->da),
            },
            [4] = { /* .debug_frame */
                .sh_type = SHT_PROGBITS,
                .sh_offset = sizeof(struct ElfImage),
            },
            [5] = { /* .symtab */
                .sh_type = SHT_SYMTAB,
                .sh_offset = offsetof(struct ElfImage, sym),
                .sh_size = sizeof(img->sym),
                .sh_info = 1,
                .sh_link = ARRAY_SIZE(img->shdr) - 1,
                .sh_entsize = sizeof(ElfW(Sym)),
            },
            [6] = { /* .strtab */
                .sh_type = SHT_STRTAB,
                .sh_offset = offsetof(struct ElfImage, str),
                .sh_size = sizeof(img->str),
            }
        },
        .sym = {
            [1] = { /* code_gen_buffer */
                .st_info = ELF_ST_INFO(STB_GLOBAL, STT_FUNC),
                .st_shndx = 1,
            }
        },
        .di = {
            .len = sizeof(struct DebugInfo) - 4,
            .version = 2,
            .ptr_size = sizeof(void *),
            .cu_die = 1,
            .cu_lang = 0x8001,  /* DW_LANG_Mips_Assembler */
            .fn_die = 2,
            .fn_name = "code_gen_buffer"
        },
        .da = {
            1,          /* abbrev number (the cu) */
            0x11, 1,    /* DW_TAG_compile_unit, has children */
            0x13, 0x5,  /* DW_AT_language, DW_FORM_data2 */
            0x11, 0x1,  /* DW_AT_low_pc, DW_FORM_addr */
            0x12, 0x1,  /* DW_AT_high_pc, DW_FORM_addr */
            0, 0,       /* end of abbrev */
            2,          /* abbrev number (the fn) */
            0x2e, 0,    /* DW_TAG_subprogram, no children */
            0x3, 0x8,   /* DW_AT_name, DW_FORM_string */
            0x11, 0x1,  /* DW_AT_low_pc, DW_FORM_addr */
            0x12, 0x1,  /* DW_AT_high_pc, DW_FORM_addr */
            0, 0,       /* end of abbrev */
            0           /* no more abbrev */
        },
        .str = "\0" ".text\0" ".debug_info\0" ".debug_abbrev\0"
               ".debug_frame\0" ".symtab\0" ".strtab\0" "code_gen_buffer",
    };

    /* We only need a single jit entry; statically allocate it.  */
    static struct jit_code_entry one_entry;

    uintptr_t buf = (uintptr_t)buf_ptr;
    size_t img_size = sizeof(struct ElfImage) + debug_frame_size;
    DebugFrameHeader *dfh;

    img = g_malloc(img_size);
    *img = img_template;

    img->phdr.p_vaddr = buf;
    img->phdr.p_paddr = buf;
    img->phdr.p_memsz = buf_size;

    img->shdr[1].sh_name = find_string(img->str, ".text");
    img->shdr[1].sh_addr = buf;
    img->shdr[1].sh_size = buf_size;

    img->shdr[2].sh_name = find_string(img->str, ".debug_info");
    img->shdr[3].sh_name = find_string(img->str, ".debug_abbrev");

    img->shdr[4].sh_name = find_string(img->str, ".debug_frame");
    img->shdr[4].sh_size = debug_frame_size;

    img->shdr[5].sh_name = find_string(img->str, ".symtab");
    img->shdr[6].sh_name = find_string(img->str, ".strtab");

    img->sym[1].st_name = find_string(img->str, "code_gen_buffer");
    img->sym[1].st_value = buf;
    img->sym[1].st_size = buf_size;

    img->di.cu_low_pc = buf;
    img->di.cu_high_pc = buf + buf_size;
    img->di.fn_low_pc = buf;
    img->di.fn_high_pc = buf + buf_size;

    dfh = (DebugFrameHeader *)(img + 1);
    memcpy(dfh, debug_frame, debug_frame_size);
    dfh->fde.func_start = buf;
    dfh->fde.func_len = buf_size;

#ifdef DEBUG_JIT
    /* Enable this block to be able to debug the ELF image file creation.
       One can use readelf, objdump, or other inspection utilities.  */
    {
        g_autofree char *jit = g_strdup_printf("%s/qemu.jit", g_get_tmp_dir());
        FILE *f = fopen(jit, "w+b");
        if (f) {
            if (fwrite(img, img_size, 1, f) != img_size) {
                /* Avoid stupid unused return value warning for fwrite.  */
            }
            fclose(f);
        }
    }
#endif

    one_entry.symfile_addr = img;
    one_entry.symfile_size = img_size;

    __jit_debug_descriptor.action_flag = JIT_REGISTER_FN;
    __jit_debug_descriptor.relevant_entry = &one_entry;
    __jit_debug_descriptor.first_entry = &one_entry;
    __jit_debug_register_code();
}
#else
/* No support for the feature.  Provide the entry point expected by exec.c,
   and implement the internal function we declared earlier.  */

static void tcg_register_jit_int(const void *buf, size_t size,
                                 const void *debug_frame,
                                 size_t debug_frame_size)
{
}

void tcg_register_jit(const void *buf, size_t buf_size)
{
}
#endif /* ELF_HOST_MACHINE */

#if !TCG_TARGET_MAYBE_vec
void tcg_expand_vec_op(TCGOpcode o, TCGType t, unsigned e, TCGArg a0, ...)
{
    g_assert_not_reached();
}
#endif
