/*
 * host-signal.h: signal info dependent on the host architecture
 *
 * Copyright (C) 2021 Linaro Limited
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#ifndef X86_64_HOST_SIGNAL_H
#define X86_64_HOST_SIGNAL_H

#include "qemu/bswap.h"
#include "tcg/tcg.h"

/* The third argument to a SA_SIGINFO handler is ucontext_t. */
typedef ucontext_t host_sigcontext;

static inline uintptr_t host_signal_pc(host_sigcontext *uc)
{
    return uc->uc_mcontext.gregs[REG_RIP];
}

static inline void host_signal_set_pc(host_sigcontext *uc, uintptr_t pc)
{
    uc->uc_mcontext.gregs[REG_RIP] = pc;
}

static inline void *host_signal_mask(host_sigcontext *uc)
{
    return &uc->uc_sigmask;
}

#ifdef TCG_TARGET_HAS_INLINE_QEMU_LDST
/* The integer registers in TCGReg order, for cpu_restore_lazy_globals(). */
static inline void host_signal_fault_regs(host_sigcontext *uc,
                                          TCGFaultRegs *regs)
{
    static const uint8_t map[] = {
        REG_RAX, REG_RCX, REG_RDX, REG_RBX, REG_RSP, REG_RBP, REG_RSI, REG_RDI,
        REG_R8, REG_R9, REG_R10, REG_R11, REG_R12, REG_R13, REG_R14, REG_R15,
    };

    QEMU_BUILD_BUG_ON(ARRAY_SIZE(map) != ARRAY_SIZE(regs->reg));
    for (int i = 0; i < ARRAY_SIZE(map); i++) {
        regs->reg[i] = uc->uc_mcontext.gregs[map[i]];
    }
    regs->carry = uc->uc_mcontext.gregs[REG_EFL] & 1;
}

/*
 * If the fault at @uc, in generated code, was raised by the backend for a
 * misaligned guest access, set the pc to the insn that would have done the
 * access, and return true with the guest address and kind of the access.
 */
#define HOST_SIGNAL_ALIGN_TRAP
static inline bool host_signal_align_trap(host_sigcontext *uc,
                                          uint64_t *addr, bool *is_write)
{
    const uint8_t *pc = (const uint8_t *)uc->uc_mcontext.gregs[REG_RIP];
    TCGFaultRegs regs;

    if (pc[0] != TCG_X86_ALIGN_TRAP) {
        return false;
    }
    host_signal_fault_regs(uc, &regs);
    *addr = regs.reg[pc[1] & 15] + ldl_he_p(pc + 2);
    *is_write = pc[1] & TCG_X86_ALIGN_TRAP_WRITE;
    uc->uc_mcontext.gregs[REG_RIP] = (uintptr_t)(pc - ldl_he_p(pc + 6));
    return true;
}
#endif

static inline bool host_signal_write(siginfo_t *info, host_sigcontext *uc)
{
    return uc->uc_mcontext.gregs[REG_TRAPNO] == 0xe
        && (uc->uc_mcontext.gregs[REG_ERR] & 0x2);
}

#endif
