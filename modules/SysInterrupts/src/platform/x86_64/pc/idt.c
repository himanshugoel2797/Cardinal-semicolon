/**
 * Copyright (c) 2017 Himanshu Goel
 *
 * This software is released under the MIT License.
 * https://opensource.org/licenses/MIT
 */

#include <stdint.h>
#include <string.h>
#include <stddef.h>
#include <stdlib.h>
#include <types.h>
#include <cardinal/local_spinlock.h>
#include "elf.h"
#include "tls_util.h"
#include "SysInterrupts/interrupts.h"

#define IDT_ENTRY_COUNT (256)
#define IDT_HANDLER_CNT (16)
#define IDT_ENTRY_HANDLER_SIZE (64)
#define IDT_TYPE_INTR (0xE)

typedef struct
{
    uint32_t offset0 : 16;
    uint32_t seg_select : 16;
    uint32_t ist : 3;
    uint32_t zr0 : 5;
    uint32_t type : 4;
    uint32_t zr1 : 1;
    uint32_t dpl : 2;
    uint32_t p : 1;
    uint32_t offset1 : 16;
    uint32_t offset2 : 32;
    uint32_t zr2 : 32;
} idt_t;

typedef struct PACKED
{
    uint16_t limit;
    idt_t *base;
} idtr_t;

typedef struct
{
    uint64_t rsp;
    uint64_t r15;
    uint64_t r14;
    uint64_t r13;
    uint64_t r12;
    uint64_t r11;
    uint64_t r10;
    uint64_t r9;
    uint64_t r8;
    uint64_t rdi;
    uint64_t rsi;
    uint64_t rbp;
    uint64_t rdx;
    uint64_t rcx;
    uint64_t rbx;
    uint64_t rax;
    uint64_t int_no;
    uint64_t err_code;
    uint64_t rip;
    uint64_t cs;
    uint64_t rflags;
    uint64_t useresp;
    uint64_t ss;
} regs_t;

typedef struct
{
    idt_t *idt;
    regs_t *reg_state;
    regs_t *reg_ref;
    // Separate copy of the interrupted kernel RSP/SS for ring0 traps. In long
    // mode the CPU pushes SS:RSP even on a same-privilege interrupt; keeping
    // these out of the useresp/ss names avoids ever treating a ring0 frame's
    // kernel stack pointer as a user stack pointer.
    uint64_t kernel_rsp;
    uint64_t kernel_ss;
} tls_idt_t;

static TLS tls_idt_t *idt = NULL;
static char idt_handlers[IDT_ENTRY_COUNT][IDT_ENTRY_HANDLER_SIZE];
// volatile: the dispatch path reads these slots lock-free (see do_interrupt).
// volatile forces a real, un-cached, un-reordered load each pass; on x86-64 an
// aligned pointer-sized load/store is tear-free, so a slot is always observed as
// either a complete handler or NULL, never a half-written pointer. Writers still
// serialise under interrupt_alloc_lock so two registrations can't race.
static InterruptHandler volatile interrupt_funcs[IDT_ENTRY_COUNT][IDT_HANDLER_CNT];
static bool interrupt_blocked[IDT_ENTRY_COUNT];
static int interrupt_alloc_lock = 0;
static bool int_arr_inited = false;

// Optional death-test hook: see interrupt_set_death_hook() in interrupts.h.
// Consulted only on an unhandled CPU exception; NULL on a normal boot.
static void (*volatile g_death_hook)(int vector) = NULL;
void interrupt_set_death_hook(void (*hook)(int vector)) { g_death_hook = hook; }

void interrupt_register_handler(int irq, InterruptHandler handler)
{
    if (irq < 0 || irq >= IDT_ENTRY_COUNT)
        PANIC("Invalid interrupt vector!");

    int state = cli();
    local_spinlock_lock(&interrupt_alloc_lock);
    for (int i = 0; i < IDT_HANDLER_CNT; i++)
        if (interrupt_funcs[irq][i] == NULL)
        {
            interrupt_funcs[irq][i] = handler;
            local_spinlock_unlock(&interrupt_alloc_lock);
            sti(state);
            return;
        }
    local_spinlock_unlock(&interrupt_alloc_lock);
    sti(state);

    PANIC("Interrupt oversubscribed!");
}

void interrupt_unregister_handler(int irq, InterruptHandler handler)
{
    if (irq < 0 || irq >= IDT_ENTRY_COUNT)
        return;

    int state = cli();
    local_spinlock_lock(&interrupt_alloc_lock);
    for (int i = 0; i < IDT_HANDLER_CNT; i++)
        if (interrupt_funcs[irq][i] == handler)
        {
            interrupt_funcs[irq][i] = NULL;
        }

    local_spinlock_unlock(&interrupt_alloc_lock);
    sti(state);
}

cs_error interrupt_allocate(int cnt, interrupt_flags_t flags, int *base)
{
    if (base == NULL || cnt <= 0 || cnt > IDT_ENTRY_COUNT)
        return CS_UNKN;

    if (flags & interrupt_flags_fixed)
    {
        int start = *base;
        if (start < 0 || start >= IDT_ENTRY_COUNT || cnt > IDT_ENTRY_COUNT - start)
            return CS_UNKN;

        int state = cli();
        local_spinlock_lock(&interrupt_alloc_lock);

        for (int c = 0; c < cnt; c++)
        {
            if (interrupt_blocked[start + c])
            {
                local_spinlock_unlock(&interrupt_alloc_lock);
                sti(state);
                return CS_UNKN;
            }
        }

        if (flags & interrupt_flags_exclusive)
            for (int c = 0; c < cnt; c++)
                interrupt_blocked[start + c] = true;

        local_spinlock_unlock(&interrupt_alloc_lock);
        sti(state);
        return CS_OK;
    }
    else
    {
        //if fixed allocation works, use it
        if (*base != 0)
        {
            cs_error err = interrupt_allocate(cnt, flags | interrupt_flags_fixed, base);
            if (err == CS_OK)
                return CS_OK;
        }

        if (cnt > IDT_ENTRY_COUNT - 32)
            return CS_UNKN;

        //find a block that does work
        int state = cli();
        local_spinlock_lock(&interrupt_alloc_lock);

        int run_off = 32; //IRQs start at 32 for x86
        int run_len = 0;
        for (int i = 32; i < IDT_ENTRY_COUNT; i++)
        {
            if (interrupt_blocked[i])
            {
                run_len = 0;
                run_off = i + 1;
            }
            else
            {
                if (run_len == 0)
                    run_off = i;
                run_len++;

                // Check as soon as the run reaches cnt, so a free block ending
                // exactly at vector 255 is found too.
                if (run_len >= cnt)
                {
                    if (flags & interrupt_flags_exclusive)
                        for (int c = 0; c < cnt; c++)
                            interrupt_blocked[run_off + c] = true;

                    *base = run_off;
                    local_spinlock_unlock(&interrupt_alloc_lock);
                    sti(state);
                    return CS_OK;
                }
            }
        }

        local_spinlock_unlock(&interrupt_alloc_lock);
        sti(state);
        return CS_UNKN;
    }
}

//Human-readable names for the architecturally-defined CPU exception vectors
//(0..31). Anything outside the table is a device IRQ or software interrupt.
static const char *exception_names[32] = {
    "#DE Divide Error",
    "#DB Debug",
    "NMI",
    "#BP Breakpoint",
    "#OF Overflow",
    "#BR BOUND Range Exceeded",
    "#UD Invalid Opcode",
    "#NM Device Not Available",
    "#DF Double Fault",
    "Coprocessor Segment Overrun",
    "#TS Invalid TSS",
    "#NP Segment Not Present",
    "#SS Stack-Segment Fault",
    "#GP General Protection Fault",
    "#PF Page Fault",
    "(reserved 15)",
    "#MF x87 FP Exception",
    "#AC Alignment Check",
    "#MC Machine Check",
    "#XM SIMD FP Exception",
    "#VE Virtualization Exception",
    "#CP Control Protection Exception",
    "(reserved 22)", "(reserved 23)", "(reserved 24)", "(reserved 25)",
    "(reserved 26)", "(reserved 27)", "(reserved 28)", "(reserved 29)",
    "(reserved 30)", "(reserved 31)"};

static uint64_t read_cr2(void)
{
    uint64_t v;
    __asm__ volatile("mov %%cr2, %0" : "=r"(v));
    return v;
}

//Read the local APIC id straight from CPUID leaf 1 (EBX[31:24]). This avoids
//touching the per-core TLS APIC state, so it is safe to call from a fault on a
//core whose dispatch state is not yet initialised.
static uint32_t raw_apic_id(void)
{
    uint32_t eax = 1, ebx = 0, ecx = 0, edx = 0;
    __asm__ volatile("cpuid"
                     : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx)
                     : "a"(eax));
    return ebx >> 24;
}

static void dump_u64(const char *label, uint64_t v)
{
    char tmp[20];
    DEBUG_PRINT(label);
    DEBUG_PRINT(ltoa(v, tmp, 16));
    DEBUG_PRINT("\r\n");
}

//Dump the full trap frame for a CPU exception. Uses only `regs` (the on-stack
//frame), the separate kernel rsp/ss passed by the dispatcher, and CPUID, never
//the per-core TLS dispatch state, so it stays valid even when that state is the
//thing that is broken.
static void dump_trap_frame(regs_t *regs, uint64_t kernel_rsp, uint64_t kernel_ss)
{
    char tmp[20];
    bool from_user = (regs->cs & 3) != 0;
    uint64_t rsp = from_user ? regs->useresp : kernel_rsp;
    uint64_t ss = from_user ? regs->ss : kernel_ss;

    DEBUG_PRINT("\r\n==== CPU EXCEPTION ====\r\n");
    DEBUG_PRINT("vector : 0x");
    DEBUG_PRINT(ltoa(regs->int_no, tmp, 16));
    DEBUG_PRINT(" ");
    if (regs->int_no < 32)
        DEBUG_PRINT(exception_names[regs->int_no]);
    DEBUG_PRINT("\r\n");
    dump_u64("apicid : 0x", raw_apic_id());
    dump_u64("err    : 0x", regs->err_code);
    if (regs->int_no == 14)
        dump_u64("cr2    : 0x", read_cr2());
    dump_u64("rip    : 0x", regs->rip);
    dump_u64("cs     : 0x", regs->cs);
    {
        // Active + kernel GS bases: a garbage active GS makes any per-core TLS
        // (%gs:...) access -- e.g. the APIC timer handler's apic_state -- fault.
        uint32_t lo, hi;
        __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(0xC0000101));
        dump_u64("gsbase : 0x", ((uint64_t)hi << 32) | lo);
        __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(0xC0000102));
        dump_u64("kgsbase: 0x", ((uint64_t)hi << 32) | lo);
    }
    dump_u64("rflags : 0x", regs->rflags);
    dump_u64("rsp    : 0x", rsp);
    dump_u64("ss     : 0x", ss);
    dump_u64("rax    : 0x", regs->rax);
    dump_u64("rbx    : 0x", regs->rbx);
    dump_u64("rcx    : 0x", regs->rcx);
    dump_u64("rdx    : 0x", regs->rdx);
    dump_u64("rsi    : 0x", regs->rsi);
    dump_u64("rdi    : 0x", regs->rdi);
    dump_u64("rbp    : 0x", regs->rbp);
    dump_u64("r8     : 0x", regs->r8);
    dump_u64("r9     : 0x", regs->r9);
    dump_u64("r10    : 0x", regs->r10);
    dump_u64("r11    : 0x", regs->r11);
    dump_u64("r12    : 0x", regs->r12);
    dump_u64("r13    : 0x", regs->r13);
    dump_u64("r14    : 0x", regs->r14);
    dump_u64("r15    : 0x", regs->r15);
    // Stack scan: a wild jump (a CALL through a corrupted code pointer) leaves the
    // caller's return address near the top of stack -- print every kernel/module
    // high-half word from rsp so the call chain that reached the bad pointer can be
    // resolved offline (addr2line against build/kernel/kernel.bin). This runs in
    // an exception handler, so it must never touch an unmapped page: only scan a
    // high-half, aligned rsp that lies in the same already-mapped page as the trap
    // frame, and never cross that page boundary.
    uint64_t sp = rsp;
    uint64_t frame_page = ((uint64_t)regs) & ~0xfffULL;
    if (sp >= 0xffffffff80000000ull && (sp & 7) == 0 &&
        (sp & ~0xfffULL) == frame_page)
    {
        uint64_t page_end = frame_page + 0x1000ULL;
        DEBUG_PRINT("stack  :\r\n");
        uint64_t *s = (uint64_t *)sp;
        for (int i = 0; i < 64 && ((uint64_t)(s + i + 1) <= page_end); i++)
        {
            uint64_t w = s[i];
            if (w >= 0xffffffff80000000ull)
                dump_u64("  [stk] 0x", w);
        }
    }
    DEBUG_PRINT("=======================\r\n");
}

void idt_mainhandler(regs_t *regs)
{
    bool from_user = (regs->cs & 3) != 0;
    if (from_user)
        __asm__ volatile("swapgs");

    // Capture the kernel-mode return stack separately from the useresp/ss
    // fields. (In long mode the CPU pushes SS:RSP on every interrupt, including
    // ring0; for a ring0 trap they hold the interrupted kernel stack.)
    uint64_t kernel_rsp = 0;
    uint64_t kernel_ss = 0;
    if (!from_user)
    {
        kernel_rsp = regs->useresp;
        kernel_ss = regs->ss;
    }

    //Store the registers in the processor interrupt state
    regs->int_no = (uint8_t)regs->int_no;

    //Defensive guard: if this core took an interrupt before its per-core
    //dispatch state (idt/reg_state) was initialised, fail with a legible panic
    //naming the core instead of dereferencing NULL and cascading into a double
    //fault. This is the failure mode that blocks live AP scheduling.
    if (idt == NULL || idt->reg_state == NULL)
    {
        dump_trap_frame(regs, kernel_rsp, kernel_ss);
        PANIC("SysInterrupts: interrupt on core with uninitialised dispatch state (idt/reg_state NULL)");
    }

    idt->kernel_rsp = kernel_rsp;
    idt->kernel_ss = kernel_ss;

    memcpy(idt->reg_state, regs, sizeof(regs_t));
    idt->reg_ref = regs;

    bool handled = false;

    int state = cli();

    // Lock-free dispatch: interrupt_alloc_lock is global; holding it here
    // serialised every core's interrupt handling (incl. the scheduler tick),
    // starving AP/BSP preemption. interrupt_funcs is volatile (aligned, tear-free
    // pointer loads on x86-64), so we read each slot without the lock.
    for (int i = 0; i < IDT_HANDLER_CNT; i++)
    {
        InterruptHandler h = interrupt_funcs[regs->int_no][i];
        if (h != NULL)
        {
            h(regs->int_no);
            handled = true;
        }
    }

    if (!handled)
    {
        if (regs->int_no < 32)
        {
            //Death-test hook: if a death test armed it, report the actual fault
            //vector on the harness control channel and reboot instead of
            //panicking into the debug shell. Returns (falls through to the normal
            //panic) when no death test is armed.
            if (g_death_hook != NULL)
                g_death_hook((int)regs->int_no);
            //Unhandled CPU exception: dump the full trap frame (named vector,
            //CR2 for #PF, error code, all GPRs, core APIC id) before panicking
            //so the failure is actually diagnosable.
            dump_trap_frame(regs, kernel_rsp, kernel_ss);
            PANIC("Unhandled CPU exception");
        }

        char int_num[20] = "";
        DEBUG_PRINT("Unhandled Interrupt: 0x");
        char *msg_ptr = itoa(regs->int_no, int_num, 16);
        DEBUG_PRINT(msg_ptr);
        DEBUG_PRINT(" at 0x");
        msg_ptr = ltoa(regs->rip, int_num, 16);
        DEBUG_PRINT(msg_ptr);
        DEBUG_PRINT("\r\n");
    }

    // Keep interrupts disabled through all cleanup (reg_ref, EOI, swapgs) so a
    // nested interrupt cannot overwrite reg_state/reg_ref or the IST frame.
    idt->reg_ref = NULL;

    if (regs->int_no >= 32)
        interrupt_sendeoi(regs->int_no);

    if ((regs->cs & 3) != 0)
    {
        regs->ss |= 3;
        __asm__ volatile("swapgs");
    }

    sti(state);
}

void interrupt_set_register_state(const interrupt_register_state_t *state)
{
    if (state != NULL)
    {
        if (idt == NULL || idt->reg_ref == NULL)
            PANIC("interrupt_set_register_state called outside interrupt context (reg_ref NULL)");

        idt->reg_ref->r15 = state->r15;
        idt->reg_ref->r14 = state->r14;
        idt->reg_ref->r13 = state->r13;
        idt->reg_ref->r12 = state->r12;
        idt->reg_ref->r11 = state->r11;
        idt->reg_ref->r10 = state->r10;
        idt->reg_ref->r9 = state->r9;
        idt->reg_ref->r8 = state->r8;
        idt->reg_ref->rdi = state->rdi;
        idt->reg_ref->rsi = state->rsi;
        idt->reg_ref->rdx = state->rdx;
        idt->reg_ref->rcx = state->rcx;
        idt->reg_ref->rbx = state->rbx;
        idt->reg_ref->rax = state->rax;

        idt->reg_ref->rflags = state->rflags;
        idt->reg_ref->rip = state->rip;

        idt->reg_ref->cs = state->cs;
        idt->reg_ref->rbp = state->rbp;

        if ((state->cs & 3) != 0)
        {
            // Return to user mode: user RSP/SS.
            idt->reg_ref->ss = state->ss;
            idt->reg_ref->useresp = state->rsp;
        }
        else
        {
            // Return to ring0: keep the kernel RSP/SS in the separate TLS copy
            // and place them in the long-mode IRET frame slots (the CPU pushes
            // and IRETQ consumes SS:RSP even for same-privilege returns).
            idt->kernel_ss = state->ss;
            idt->kernel_rsp = state->rsp;
            idt->reg_ref->ss = state->ss;
            idt->reg_ref->useresp = state->rsp;
        }
    }
}

void interrupt_get_register_state(interrupt_register_state_t *state)
{
    if (state != NULL)
    {
        if (idt == NULL || idt->reg_ref == NULL)
            PANIC("interrupt_get_register_state called outside interrupt context (reg_ref NULL)");

        state->r15 = idt->reg_ref->r15;
        state->r14 = idt->reg_ref->r14;
        state->r13 = idt->reg_ref->r13;
        state->r12 = idt->reg_ref->r12;
        state->r11 = idt->reg_ref->r11;
        state->r10 = idt->reg_ref->r10;
        state->r9 = idt->reg_ref->r9;
        state->r8 = idt->reg_ref->r8;
        state->rdi = idt->reg_ref->rdi;
        state->rsi = idt->reg_ref->rsi;
        state->rdx = idt->reg_ref->rdx;
        state->rcx = idt->reg_ref->rcx;
        state->rbx = idt->reg_ref->rbx;
        state->rax = idt->reg_ref->rax;

        state->rflags = idt->reg_ref->rflags;
        state->rip = idt->reg_ref->rip;

        state->cs = idt->reg_ref->cs;
        state->rbp = idt->reg_ref->rbp;

        if ((idt->reg_ref->cs & 3) != 0)
        {
            state->ss = idt->reg_ref->ss;
            state->rsp = idt->reg_ref->useresp;
        }
        else
        {
            state->ss = idt->kernel_ss;
            state->rsp = idt->kernel_rsp;
        }
    }
}

NAKED NORETURN static void idt_defaulthandler()
{
    __asm__ volatile(
        "pushq %rbx\n\t"
        "pushq %rcx\n\t"
        "pushq %rdx\n\t"
        "pushq %rbp\n\t"
        "pushq %rsi\n\t"
        "pushq %rdi\n\t"
        "pushq %r8\n\t"
        "pushq %r9\n\t"
        "pushq %r10\n\t"
        "pushq %r11\n\t"
        "pushq %r12\n\t"
        "pushq %r13\n\t"
        "pushq %r14\n\t"
        "pushq %r15\n\t"
        "movq %rsp, %rdi\n\t"
        "pushq %rdi\n\t"
        "movq %rsp, %rdi\n\t"
        "callq idt_mainhandler\n\t"
        "popq %rdi\n\t"
        "popq %r15\n\t"
        "popq %r14\n\t"
        "popq %r13\n\t"
        "popq %r12\n\t"
        "popq %r11\n\t"
        "popq %r10\n\t"
        "popq %r9\n\t"
        "popq %r8\n\t"
        "popq %rdi\n\t"
        "popq %rsi\n\t"
        "popq %rbp\n\t"
        "popq %rdx\n\t"
        "popq %rcx\n\t"
        "popq %rbx\n\t"
        "popq %rax\n\t"
        "add $16, %rsp\n\t"
        "iretq\n\t");
}

static void idt_fillswinterrupthandler(char *idt_handler, uint8_t intNum, uint8_t pushToStack)
{
    int index = 0;

    //Push dummy error code if the interrupt doesn't do so
    if (pushToStack)
    {
        idt_handler[index++] = 0x6a; //Push
        idt_handler[index++] = pushToStack;
    }

    idt_handler[index++] = 0x6a;   //Push
    idt_handler[index++] = intNum; //Push the interrupt number to stack

    //push jump address and ret
    idt_handler[index++] = 0x50; //push %%rax
    idt_handler[index++] = 0x48; //movq idt_defaulthandler, %%rax
    idt_handler[index++] = 0xb8;
    idt_handler[index++] = ((uint64_t)(idt_defaulthandler)) & 0xff;
    idt_handler[index++] = ((uint64_t)(idt_defaulthandler) >> (8)) & 0xff;
    idt_handler[index++] = ((uint64_t)(idt_defaulthandler) >> (16)) & 0xff;
    idt_handler[index++] = ((uint64_t)(idt_defaulthandler) >> (24)) & 0xff;
    idt_handler[index++] = ((uint64_t)(idt_defaulthandler) >> 32) & 0xff;
    idt_handler[index++] = ((uint64_t)(idt_defaulthandler) >> (32 + 8)) & 0xff;
    idt_handler[index++] = ((uint64_t)(idt_defaulthandler) >> (32 + 16)) & 0xff;
    idt_handler[index++] = ((uint64_t)(idt_defaulthandler) >> (32 + 24)) & 0xff;
    //*(uint32_t*)&idt_handler[index] = 0x11223344;
    //index += 3;
    idt_handler[index++] = 0x50; //push %%rax
    idt_handler[index++] = 0xC3; //retq
}

int idt_init()
{
    if (idt == NULL)
        idt = (TLS tls_idt_t *)intr_tls_alloc(sizeof(tls_idt_t));
    idt->idt = malloc(IDT_ENTRY_COUNT * sizeof(idt_t));
    idt->reg_state = malloc(sizeof(regs_t));

    //Fill the IDT
    idt_t *idt_lcl = idt->idt;

    int pushesToStack = 1;
    if (!int_arr_inited)
    {

        for (int i = 0; i < IDT_ENTRY_COUNT; i++)
        {
            if (i == 8 || (i >= 10 && i <= 14))
                pushesToStack = 0;
            idt_fillswinterrupthandler(idt_handlers[i], i, pushesToStack); //If pushesToStack is non-zero, the value will be pushed to stack

            interrupt_blocked[i] = false;
            for (int j = 0; j < IDT_HANDLER_CNT; j++)
                interrupt_funcs[i][j] = NULL;

            pushesToStack = 1;
        }

        int_arr_inited = true;
    }

    for (int i = 0; i < IDT_ENTRY_COUNT; i++)
    {
        //Setup interrupts
        idt_lcl[i].offset0 = (uint64_t)idt_handlers[i] & 0xFFFF;
        idt_lcl[i].offset1 = ((uint64_t)idt_handlers[i] >> 16) & 0xFFFF;
        idt_lcl[i].offset2 = ((uint64_t)idt_handlers[i] >> 32) & 0xFFFFFFFF;
        idt_lcl[i].seg_select = 0x08;
        idt_lcl[i].type = IDT_TYPE_INTR;
        idt_lcl[i].p = 1;
        idt_lcl[i].dpl = 0;
        //Route fatal CPU exceptions onto the per-core IST fault stacks set up in
        //gdt_init: #DF (8) gets its own (IST2) so it survives a fault inside an
        //IST1 handler; every other architectural exception (0..31) uses IST1.
        //Device IRQs and software interrupts (>=32) keep the current stack (0),
        //since they nest on the running task's kernel stack by design.
        if (i == 8)
            idt_lcl[i].ist = 2;
        else if (i < 32)
            idt_lcl[i].ist = 1;
        else
            idt_lcl[i].ist = 0;
        idt_lcl[i].zr0 = 0;
        idt_lcl[i].zr1 = 0;
        idt_lcl[i].zr2 = 0;
    }

    idtr_t idtr;
    idtr.limit = sizeof(idt_t) * IDT_ENTRY_COUNT - 1;
    idtr.base = idt->idt;

    __asm__ volatile("lidt (%0)" ::"r"(&idtr));

    return 0;
}