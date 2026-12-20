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

#ifndef I386_TCG_TARGET_H
#define I386_TCG_TARGET_H

#define TCG_TARGET_INSN_UNIT_SIZE  1

#define TCG_TARGET_NB_REGS   48
#define MAX_CODE_GEN_BUFFER_SIZE  (2 * GiB)

typedef enum {
    TCG_REG_NONE = -1,
    TCG_REG_EAX = 0,
    TCG_REG_ECX,
    TCG_REG_EDX,
    TCG_REG_EBX,
    TCG_REG_ESP,
    TCG_REG_EBP,
    TCG_REG_ESI,
    TCG_REG_EDI,

    TCG_REG_R8,
    TCG_REG_R9,
    TCG_REG_R10,
    TCG_REG_R11,
    TCG_REG_R12,
    TCG_REG_R13,
    TCG_REG_R14,
    TCG_REG_R15,

    TCG_REG_XMM0,
    TCG_REG_XMM1,
    TCG_REG_XMM2,
    TCG_REG_XMM3,
    TCG_REG_XMM4,
    TCG_REG_XMM5,
    TCG_REG_XMM6,
    TCG_REG_XMM7,
    TCG_REG_XMM8,
    TCG_REG_XMM9,
    TCG_REG_XMM10,
    TCG_REG_XMM11,
    TCG_REG_XMM12,
    TCG_REG_XMM13,
    TCG_REG_XMM14,
    TCG_REG_XMM15,

    /* These need an EVEX encoding. */
    TCG_REG_XMM16,
    TCG_REG_XMM17,
    TCG_REG_XMM18,
    TCG_REG_XMM19,
    TCG_REG_XMM20,
    TCG_REG_XMM21,
    TCG_REG_XMM22,
    TCG_REG_XMM23,
    TCG_REG_XMM24,
    TCG_REG_XMM25,
    TCG_REG_XMM26,
    TCG_REG_XMM27,
    TCG_REG_XMM28,
    TCG_REG_XMM29,
    TCG_REG_XMM30,
    TCG_REG_XMM31,

    TCG_REG_RAX = TCG_REG_EAX,
    TCG_REG_RCX = TCG_REG_ECX,
    TCG_REG_RDX = TCG_REG_EDX,
    TCG_REG_RBX = TCG_REG_EBX,
    TCG_REG_RSP = TCG_REG_ESP,
    TCG_REG_RBP = TCG_REG_EBP,
    TCG_REG_RSI = TCG_REG_ESI,
    TCG_REG_RDI = TCG_REG_EDI,

    TCG_AREG0 = TCG_REG_EBP,
    TCG_REG_CALL_STACK = TCG_REG_ESP
} TCGReg;

#define TCG_REG_ZERO  TCG_REG_NONE

/*
 * In user mode a guest load or store without an alignment check is inline
 * code.  A backend that defines TCG_TARGET_HAS_INLINE_QEMU_LDST must provide
 * - TCG_TARGET_NB_FAULT_REGS: host registers 0 to N-1 may hold globals that
 *   are not in env when such an access faults; others are stored before it,
 * - host_signal_fault_regs() in linux-user's host-signal.h, to read them,
 *   and the carry flag if it defines TCG_TARGET_HAS_carry_reuse,
 * - in tcg-target.c.inc, tcg_target_qemu_ldst_may_call(),
 *   tcg_target_qemu_ldst_ofs_ok() and
 *   tcg_target_qemu_ldst_fault_keeps_regs().
 */
#define TCG_TARGET_HAS_INLINE_QEMU_LDST
#define TCG_TARGET_HAS_loop_tb
#define TCG_TARGET_LOOP_SCRATCH_REGS  5
#define TCG_TARGET_NB_FAULT_REGS  16    /* RAX to R15 */

/*
 * For a misaligned user-mode access that the guest does not allow.  HLT is
 * privileged, so it raises SIGSEGV.  We use it for nothing else.  After it:
 * 1 byte: the address register, with bit 7 set for a write;
 * 4 bytes: a constant to add to the address;
 * 4 bytes: the distance from the insn of the access to the HLT.
 * See host_signal_align_trap().
 */
#define TCG_X86_ALIGN_TRAP        0xf4
#define TCG_X86_ALIGN_TRAP_WRITE  0x80

#endif
