/**
 * Copyright (c) 2018 Himanshu Goel
 *
 * This software is released under the MIT License.
 * https://opensource.org/licenses/MIT
 */
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <types.h>

#include "SysMP/mp.h"
#include "SysUser/syscall.h"

typedef struct
{
    uint64_t rip;
    uint64_t rflags;
    uint64_t rsp;
    uint64_t rbp;
    uint64_t rbx;
    uint64_t r12;
    uint64_t r13;
    uint64_t r14;
    uint64_t r15;
    uint64_t rdi;
    uint64_t rsi;
    uint64_t rdx;
    uint64_t r8;
    uint64_t r9;
    uint64_t r10;
} register_state_t;

typedef struct
{
    void *kernel_stack;
    register_state_t registers;
    void **syscall_set_table[SYSCALL_SET_COUNT];
} syscall_state_t;
TLS syscall_state_t *syscall_state = NULL;

// The syscall handler below addresses these fields with fixed GS-relative
// offsets. Keep the struct layout and the asm offsets in sync.
_Static_assert(offsetof(syscall_state_t, registers) == 0x8,
               "syscall state registers offset mismatch");
_Static_assert(offsetof(register_state_t, rdi) == 0x48,
               "syscall register rdi offset mismatch");
_Static_assert(offsetof(register_state_t, r10) == 0x70,
               "syscall register r10 offset mismatch");
_Static_assert(offsetof(syscall_state_t, syscall_set_table) == 0x80,
               "syscall state table offset mismatch");

// Copy a register_state_t field by field. A plain struct assignment through a
// __seg_gs (address space 256) pointer makes clang emit an llvm.memcpy in that
// address space, which its backend cannot lower ("cannot lower memory intrinsic
// in address space 256"). Scalar field copies sidestep the intrinsic.
#define COPY_REGISTER_STATE(dst, src)        \
    do {                                     \
        (dst).rip = (src).rip;               \
        (dst).rflags = (src).rflags;         \
        (dst).rsp = (src).rsp;               \
        (dst).rbp = (src).rbp;               \
        (dst).rbx = (src).rbx;               \
        (dst).r12 = (src).r12;               \
        (dst).r13 = (src).r13;               \
        (dst).r14 = (src).r14;               \
        (dst).r15 = (src).r15;               \
        (dst).rdi = (src).rdi;               \
        (dst).rsi = (src).rsi;               \
        (dst).rdx = (src).rdx;               \
        (dst).r8 = (src).r8;                 \
        (dst).r9 = (src).r9;                 \
        (dst).r10 = (src).r10;               \
    } while (0)

static void *syscall_funcs[SYSCALL_COUNT];

PRIVATE NAKED NORETURN void syscall_handler(void)
{
    // Save the register state to TLS space, switch to the kernel stack, and
    // dispatch through the per-core syscall tables. Invalid or unregistered
    // calls return CS_UNKN to user mode rather than panicking the kernel.
    __asm__ volatile(

                                  "swapgs\r\n"
                                  "cmp $" S_(SYSCALL_SET_COUNT) ", %r13\r\n"
                                  "jae syscall_outofrange_handler\r\n"
                                  "cmp $" S_(SYSCALL_COUNT) ", %r12\r\n"
                                  "jae syscall_outofrange_handler\r\n"

                                  // Load the TLS-relative syscall_state pointer
                                  // with a 64-bit absolute relocation; modules can
                                  // be loaded anywhere in the kernel address space.
                                  "movq %rsp, %rax\r\n"
                                  "movabsq $syscall_state, %rsp\r\n"
                                  "movq (%rsp), %rsp\r\n"
                                  "testq %rsp, %rsp\r\n"
                                  "jz syscall_nullstate_handler\r\n"
                                  "movq %rcx, %gs:0x8(%rsp)\r\n"  //RIP
                                  "movq %r11, %gs:0x10(%rsp)\r\n" //RFLAGS
                                  "movq %rax, %gs:0x18(%rsp)\r\n" //RSP
                                  "movq %rbp, %gs:0x20(%rsp)\r\n" //RBP
                                  "movq %rbx, %gs:0x28(%rsp)\r\n" //RBX
                                  "movq %r12, %gs:0x30(%rsp)\r\n" //R12
                                  "movq %r13, %gs:0x38(%rsp)\r\n" //R13
                                  "movq %r14, %gs:0x40(%rsp)\r\n" //R14
                                  "movq %r15, %gs:0x48(%rsp)\r\n" //R15
                                  "movq %rdi, %gs:0x50(%rsp)\r\n" //RDI
                                  "movq %rsi, %gs:0x58(%rsp)\r\n" //RSI
                                  "movq %rdx, %gs:0x60(%rsp)\r\n" //RDX
                                  "movq %r8, %gs:0x68(%rsp)\r\n"  //R8
                                  "movq %r9, %gs:0x70(%rsp)\r\n"  //R9
                                  "movq %r10, %gs:0x78(%rsp)\r\n" //R10
                                  //Read the dispatch table for set r13 while rsp
                                  //still points at the TLS state, then switch to
                                  //the kernel stack. (rsp is the GS-relative
                                  //offset of syscall_state here.)
                                  "movq %gs:0x80(%rsp, %r13, 8), %rax\r\n" //syscall_set_table[%r13]
                                  "movq %gs:(%rsp), %rsp\r\n"     //Load the kernel stack pointer

                                  //Call the syscall function. The user ABI passes
                                  //argument 4 in r10; SysV C functions expect rcx.
                                  "testq %rax, %rax\r\n"
                                  "jz syscall_nullset_handler\r\n"
                                  "movq (%rax, %r12, 8), %rax\r\n" //Call syscall_set_table[%r13][%r12]
                                  "testq %rax, %rax\r\n"
                                  "jz syscall_nullhandler_handler\r\n"
                                  "movq %r10, %rcx\r\n"
                                  //Interrupts were masked by FMASK until we were
                                  //safely on the kernel stack; enable them for the
                                  //handler so blocking/preemptible syscalls work.
                                  "sti\r\n"
                                  "callq *%rax\r\n"

                                  //Restore the stored state. rsp is temporarily the
                                  //TLS offset here, so interrupts must stay off.
                                  "syscall_restore_state:\r\n"
                                  "cli\r\n"
                                  "movabsq $syscall_state, %rsp\r\n"
                                  "movq (%rsp), %rsp\r\n"
                                  "movq %gs:0x48(%rsp), %r15\r\n" //R15
                                  "movq %gs:0x40(%rsp), %r14\r\n" //R14
                                  "movq %gs:0x38(%rsp), %r13\r\n" //R13
                                  "movq %gs:0x30(%rsp), %r12\r\n" //R12
                                  "movq %gs:0x28(%rsp), %rbx\r\n" //RBX
                                  "movq %gs:0x20(%rsp), %rbp\r\n" //RBP
                                  "movq %gs:0x78(%rsp), %r10\r\n" //R10
                                  "movq %gs:0x70(%rsp), %r9\r\n"  //R9
                                  "movq %gs:0x68(%rsp), %r8\r\n"  //R8
                                  "movq %gs:0x60(%rsp), %rdx\r\n" //RDX
                                  "movq %gs:0x58(%rsp), %rsi\r\n" //RSI
                                  "movq %gs:0x50(%rsp), %rdi\r\n" //RDI
                                  "movq %gs:0x10(%rsp), %r11\r\n" //RFLAGS
                                  "movq %gs:0x8(%rsp), %rcx\r\n"  //RIP
                                  "movq %gs:0x18(%rsp), %rsp\r\n" //RSP
                                  "swapgs\r\n"
                                  "sysretq\r\n"

                                  // Invalid/unregistered syscall or set: return
                                  // CS_UNKN (-1) to the caller.
                                  "syscall_outofrange_handler:\r\n"
                                  "movq $-1, %rax\r\n"
                                  "swapgs\r\n"
                                  "sysretq\r\n"

                                  // syscall_state was not initialized on this core;
                                  // restore the user stack saved in rax and fail.
                                  "syscall_nullstate_handler:\r\n"
                                  "movq %rax, %rsp\r\n"
                                  "movq $-1, %rax\r\n"
                                  "swapgs\r\n"
                                  "sysretq\r\n"

                                  // NULL set table or NULL handler entry.
                                  "syscall_nullset_handler:\r\n"
                                  "syscall_nullhandler_handler:\r\n"
                                  "movq $-1, %rax\r\n"
                                  "jmp syscall_restore_state\r\n");
}

//Processes are started and functions called via syscall exit
PRIVATE NAKED NORETURN void user_transition(void UNUSED(*stack_base))
{
    __asm__ volatile(
        //Restore the stored state
        "cli\r\n"
        "movabsq $syscall_state, %rsp\r\n"
        "movq (%rsp), %rsp\r\n"
        "movq %gs:0x48(%rsp), %r15\r\n" //R15
        "movq %gs:0x40(%rsp), %r14\r\n" //R14
        "movq %gs:0x38(%rsp), %r13\r\n" //R13
        "movq %gs:0x30(%rsp), %r12\r\n" //R12
        "movq %gs:0x28(%rsp), %rbx\r\n" //RBX
        "movq %gs:0x20(%rsp), %rbp\r\n" //RBP
        "movq %gs:0x78(%rsp), %r10\r\n" //R10
        "movq %gs:0x70(%rsp), %r9\r\n"  //R9
        "movq %gs:0x68(%rsp), %r8\r\n"  //R8
        "movq %gs:0x60(%rsp), %rdx\r\n" //RDX
        "movq %gs:0x58(%rsp), %rsi\r\n" //RSI
        "movq %gs:0x50(%rsp), %rdi\r\n" //RDI
        "movq %gs:0x10(%rsp), %r11\r\n" //RFLAGS
        "movq %gs:0x8(%rsp), %rcx\r\n"  //RIP
        "movq %gs:0x18(%rsp), %rsp\r\n" //RSP
        "swapgs\r\n"
        "sysretq\r\n");
}

cs_error syscall_sethandler(int idx, void *func)
{
    if (idx >= 0 && idx < SYSCALL_COUNT)
    {
        syscall_funcs[idx] = func;
        return CS_OK;
    }

    return CS_UNKN;
}

cs_error syscall_set_syscallset(int idx, void **set)
{
    if (idx >= 0 && idx < SYSCALL_SET_COUNT)
    {
        syscall_state->syscall_set_table[idx] = set;
        return CS_OK;
    }

    return CS_UNKN;
}

void** syscall_get_syscallset(int idx)
{
    if (idx >= 0 && idx < SYSCALL_SET_COUNT)
        return syscall_state->syscall_set_table[idx];
    return NULL;
}

void syscall_getfullstate(void *dst)
{
    syscall_state_t *st = (syscall_state_t *)dst;
    st->kernel_stack = syscall_state->kernel_stack;
    COPY_REGISTER_STATE(st->registers, syscall_state->registers);
    for (int i = 0; i < SYSCALL_SET_COUNT; i++)
        st->syscall_set_table[i] = syscall_state->syscall_set_table[i];
}

void syscall_setfullstate(const void *state)
{
    const syscall_state_t *st = (const syscall_state_t *)state;
    syscall_state->kernel_stack = st->kernel_stack;
    COPY_REGISTER_STATE(syscall_state->registers, st->registers);
    for (int i = 0; i < SYSCALL_SET_COUNT; i++)
        syscall_state->syscall_set_table[i] = st->syscall_set_table[i];
}

void syscall_getdefaultstate(void *state, void *kernel_stack, void *user_stack, void *rip)
{
    syscall_state_t *st = (syscall_state_t *)state;
    st->kernel_stack = kernel_stack;
    st->registers.rsp = (uint64_t)user_stack;
    st->registers.rflags = 0x0202;
    st->registers.rip = (uint64_t)rip;
    st->registers.rbp = (uint64_t)user_stack;
    st->registers.rbx = 0;
    st->registers.r12 = 0;
    st->registers.r13 = 0;
    st->registers.r14 = 0;
    st->registers.r15 = 0;
    st->registers.rdi = 0;
    st->registers.rsi = 0;
    st->registers.rdx = 0;
    st->registers.r8 = 0;
    st->registers.r9 = 0;
    st->registers.r10 = 0;
    st->syscall_set_table[0] = syscall_funcs;
    for (int i = 1; i < SYSCALL_SET_COUNT; i++)
        st->syscall_set_table[i] = NULL;
}

PURE int syscall_getfullstate_size(void)
{
    return sizeof(syscall_state_t);
}

void syscall_touser(void *arg)
{
    user_transition(arg);
}

PRIVATE int syscall_plat_init()
{
    if (syscall_state == NULL)
    {
        int off = mp_tls_alloc(sizeof(syscall_state_t));
        syscall_state = (TLS syscall_state_t *)mp_tls_get(off);
        if (syscall_state == NULL)
            return -1;
    }

    // Per-core dispatch table: each core's TLS block is zeroed by
    // mp_tls_setup(), so installing set 0 here is safe/idempotent on BSP and APs.
    syscall_state->syscall_set_table[0] = syscall_funcs;

    uint64_t star_val = (0x08ull << 32) | (0x18ull << 48);
    uint64_t lstar = (uint64_t)syscall_handler;
    // IA32_FMASK (0xC0000084) only defines bits 31:0 (the RFLAGS clear-mask on
    // SYSCALL); bits 63:32 are reserved. Clear TF/IF/DF/IOPL/NT/AC on entry:
    // IF must stay clear until the handler switches to the kernel stack, then
    // syscall_handler executes sti before invoking the C handler. R11 already
    // holds the user's original RFLAGS for sysretq.
    uint64_t sfmask = 0x00047700;

    wrmsr(EFER_MSR, rdmsr(EFER_MSR) | 1); // Enable the syscall instruction
    wrmsr(0xC0000081, star_val);
    wrmsr(0xC0000082, lstar);
    wrmsr(0xC0000084, sfmask);

    return 0;
}
