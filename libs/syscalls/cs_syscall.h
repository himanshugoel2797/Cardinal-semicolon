// Copyright (c) 2018 Himanshu Goel
//
// This software is released under the MIT License.
// https://opensource.org/licenses/MIT

#ifndef CARDINAL_SYSCALLS_CS_LIB_H
#define CARDINAL_SYSCALLS_CS_LIB_H

#include <stdint.h>
#include "error.h"

// Syscall ABI:
//   number in r12, set in r13
//   args in rdi, rsi, rdx, r10, r8, r9
//   return in rax
// The kernel dispatcher saves/restores the argument registers, but the inline
// wrappers still mark them as modified (read-write outputs where used, clobbers
// otherwise) so the compiler never keeps live values in them across syscall.
// rcx and r11 are architecturally clobbered by SYSCALL/SYSRET.

static __inline uint64_t cs_syscall0(uint64_t s, uint64_t n)
{
	uint64_t ret;
    register uint64_t r12 __asm__("r12") = n;
    register uint64_t r13 __asm__("r13") = s;
    __asm__ __volatile__ ("syscall"
                          : "=a"(ret)
                          : "r"(r12), "r"(r13)
                          : "rcx", "r11", "rdi", "rsi", "rdx", "r8", "r9", "r10",
                            "memory");
	return ret;
}

static __inline uint64_t cs_syscall1(uint64_t s, uint64_t n, uint64_t a1)
{
	uint64_t ret;
    register uint64_t r12 __asm__("r12") = n;
    register uint64_t r13 __asm__("r13") = s;
    register uint64_t rdi __asm__("rdi") = a1;
	__asm__ __volatile__ ("syscall"
                          : "=a"(ret), "+r"(rdi)
                          : "r"(r12), "r"(r13)
                          : "rcx", "r11", "rsi", "rdx", "r8", "r9", "r10",
                            "memory");
	return ret;
}

static __inline uint64_t cs_syscall2(uint64_t s, uint64_t n, uint64_t a1, uint64_t a2)
{
	uint64_t ret;
    register uint64_t r12 __asm__("r12") = n;
    register uint64_t r13 __asm__("r13") = s;
    register uint64_t rdi __asm__("rdi") = a1;
    register uint64_t rsi __asm__("rsi") = a2;
	__asm__ __volatile__ ("syscall"
                          : "=a"(ret), "+r"(rdi), "+r"(rsi)
                          : "r"(r12), "r"(r13)
                          : "rcx", "r11", "rdx", "r8", "r9", "r10", "memory");
	return ret;
}

static __inline uint64_t cs_syscall3(uint64_t s, uint64_t n, uint64_t a1, uint64_t a2, uint64_t a3)
{
	uint64_t ret;
    register uint64_t r12 __asm__("r12") = n;
    register uint64_t r13 __asm__("r13") = s;
    register uint64_t rdi __asm__("rdi") = a1;
    register uint64_t rsi __asm__("rsi") = a2;
    register uint64_t rdx __asm__("rdx") = a3;
	__asm__ __volatile__ ("syscall"
                          : "=a"(ret), "+r"(rdi), "+r"(rsi), "+r"(rdx)
                          : "r"(r12), "r"(r13)
                          : "rcx", "r11", "r8", "r9", "r10", "memory");
	return ret;
}

static __inline uint64_t cs_syscall4(uint64_t s, uint64_t n, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4)
{
	uint64_t ret;
    register uint64_t r12 __asm__("r12") = n;
    register uint64_t r13 __asm__("r13") = s;
    register uint64_t rdi __asm__("rdi") = a1;
    register uint64_t rsi __asm__("rsi") = a2;
    register uint64_t rdx __asm__("rdx") = a3;
    register uint64_t r10 __asm__("r10") = a4;
	__asm__ __volatile__ ("syscall"
                          : "=a"(ret), "+r"(rdi), "+r"(rsi), "+r"(rdx), "+r"(r10)
                          : "r"(r12), "r"(r13)
                          : "rcx", "r11", "r8", "r9", "memory");
	return ret;
}

static __inline uint64_t cs_syscall5(uint64_t s, uint64_t n, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5)
{
	uint64_t ret;
    register uint64_t r12 __asm__("r12") = n;
    register uint64_t r13 __asm__("r13") = s;
    register uint64_t rdi __asm__("rdi") = a1;
    register uint64_t rsi __asm__("rsi") = a2;
    register uint64_t rdx __asm__("rdx") = a3;
    register uint64_t r10 __asm__("r10") = a4;
    register uint64_t r8 __asm__("r8") = a5;
	__asm__ __volatile__ ("syscall"
                          : "=a"(ret), "+r"(rdi), "+r"(rsi), "+r"(rdx), "+r"(r10),
                            "+r"(r8)
                          : "r"(r12), "r"(r13)
                          : "rcx", "r11", "r9", "memory");
	return ret;
}

static __inline uint64_t cs_syscall6(uint64_t s, uint64_t n, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6)
{
	uint64_t ret;
    register uint64_t r12 __asm__("r12") = n;
    register uint64_t r13 __asm__("r13") = s;
    register uint64_t rdi __asm__("rdi") = a1;
    register uint64_t rsi __asm__("rsi") = a2;
    register uint64_t rdx __asm__("rdx") = a3;
    register uint64_t r10 __asm__("r10") = a4;
    register uint64_t r8 __asm__("r8") = a5;
    register uint64_t r9 __asm__("r9") = a6;
	__asm__ __volatile__ ("syscall"
                          : "=a"(ret), "+r"(rdi), "+r"(rsi), "+r"(rdx), "+r"(r10),
                            "+r"(r8), "+r"(r9)
                          : "r"(r12), "r"(r13)
                          : "rcx", "r11", "memory");
	return ret;
}

typedef uint64_t cs_id;

#define CS_SYSCALLSET_DEFAULT 0

// Keep these in lockstep with SysTaskMgr's syscall_sethandler() registrations.
#define CS_SYSCALL_NANOSLEEP 1
#define CS_SYSCALL_TASK_MAP 2
#define CS_SYSCALL_TASK_UPDATEMAP 3
#define CS_SYSCALL_TASK_UNMAP 4
#define CS_SYSCALL_TASK_CREATE 5
#define CS_SYSCALL_TASK_START 6
#define CS_SYSCALL_ENDTASK 7
#define CS_SYSCALL_OPENSPECIALSET 8
#define CS_SYSCALL_WRITE 9

static __inline cs_error cs_nanosleep(uint64_t ns) {
    return cs_syscall1(CS_SYSCALLSET_DEFAULT, CS_SYSCALL_NANOSLEEP, ns);
}

static __inline cs_error cs_endtask() {
    return cs_syscall0(CS_SYSCALLSET_DEFAULT, CS_SYSCALL_ENDTASK);
}

static __inline cs_error cs_openspecialset(uint32_t set_id, uint32_t *call_idx) {
    return cs_syscall2(CS_SYSCALLSET_DEFAULT, CS_SYSCALL_OPENSPECIALSET, set_id, (uint64_t)call_idx);
}

// Write bytes to the kernel debug serial log. The kernel validates the range
// against the caller's address space and caps the transfer size.
static __inline cs_error cs_write(const char *buf, uint64_t len) {
    return cs_syscall2(CS_SYSCALLSET_DEFAULT, CS_SYSCALL_WRITE, (uint64_t)buf, len);
}

#endif
