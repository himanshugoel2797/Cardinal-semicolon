// Copyright (c) 2017 Himanshu Goel
//
// This software is released under the MIT License.
// https://opensource.org/licenses/MIT

#ifndef CARDINAL_X86_64_NATIVE_H
#define CARDINAL_X86_64_NATIVE_H

#define PAT_MSR (0x00000277)
#define EFER_MSR (0xC0000080)
#define IA32_APIC_BASE (0x0000001B)

#ifdef __TINYC__
// TinyCC-compatible low-level helpers: the compiler does not parse inline
// assembly, so these map to explicit x86 instruction intrinsics. Keeping the
// wrappers in C lets the rest of the OS use the same native.h interface.
__attribute__((always_inline)) static __inline void outb(const uint16_t port, const uint8_t val)
{
    __builtin_outb(port, val);
}
__attribute__((always_inline)) static __inline uint8_t inb(const uint16_t port)
{
    return (uint8_t)__builtin_inb(port);
}
__attribute__((always_inline)) static __inline void outw(const uint16_t port, const uint16_t val)
{
    __builtin_outw(port, val);
}
__attribute__((always_inline)) static __inline uint16_t inw(const uint16_t port)
{
    return (uint16_t)__builtin_inw(port);
}
__attribute__((always_inline)) static __inline void outl(const uint16_t port, const uint32_t val)
{
    __builtin_outl(port, val);
}
__attribute__((always_inline)) static __inline uint32_t inl(const uint16_t port)
{
    return (uint32_t)__builtin_inl(port);
}
__attribute__((always_inline)) static __inline void wrmsr(uint32_t msr, uint64_t val)
{
    __builtin_wrmsr(msr, val);
}
__attribute__((always_inline)) static __inline uint64_t rdmsr(uint32_t msr)
{
    return (uint64_t)__builtin_rdmsr(msr);
}
__attribute__((always_inline)) static __inline void halt(void)
{
    __builtin_halt();
}
__attribute__((always_inline)) static __inline int cli(void)
{
    return (int)__builtin_cli();
}
__attribute__((always_inline)) static __inline void sti(int state)
{
    __builtin_sti(state);
}
__attribute__((always_inline)) static __inline uint32_t popcnt64(uint64_t a)
{
    return (uint32_t)__builtin_popcnt64(a);
}
__attribute__((always_inline)) static __inline uint32_t popcnt32(uint32_t a)
{
    return (uint32_t)__builtin_popcnt32(a);
}
__attribute__((always_inline)) static __inline void pause(void)
{
    __builtin_pause();
}
#else
__attribute__((always_inline)) static __inline void outb(const uint16_t port, const uint8_t val)
{
    __asm__ volatile("outb %1, %0"
                     :
                     : "dN"(port), "a"(val));
}

__attribute__((always_inline)) static __inline uint8_t inb(const uint16_t port)
{
    uint8_t ret;
    __asm__ volatile("inb %1, %0"
                     : "=a"(ret)
                     : "dN"(port));
    return ret;
}

__attribute__((always_inline)) static __inline void outw(const uint16_t port, const uint16_t val)
{
    __asm__ volatile("outw %1, %0"
                     :
                     : "dN"(port), "a"(val));
}

__attribute__((always_inline)) static __inline uint16_t inw(const uint16_t port)
{
    uint16_t ret;
    __asm__ volatile("inw %1, %0"
                     : "=a"(ret)
                     : "dN"(port));
    return ret;
}

__attribute__((always_inline)) static __inline void outl(const uint16_t port, const uint32_t val)
{
    __asm__ volatile("outl %1, %0"
                     :
                     : "dN"(port), "a"(val));
}

__attribute__((always_inline)) static __inline uint32_t inl(const uint16_t port)
{
    uint32_t ret;
    __asm__ volatile("inl %1, %0"
                     : "=a"(ret)
                     : "dN"(port));
    return ret;
}

__attribute__((always_inline)) static __inline void wrmsr(uint32_t msr, uint64_t val)
{
    uint32_t lo = val;
    uint32_t hi = (val >> 32);
    __asm__ volatile("wrmsr" ::"a"(lo), "d"(hi), "c"(msr));
}

__attribute__((always_inline)) static __inline uint64_t rdmsr(uint32_t msr)
{
    uint32_t lo = 0, hi = 0;
    __asm__ volatile("rdmsr"
                     : "=a"(lo), "=d"(hi)
                     : "c"(msr));
    return ((uint64_t)hi << 32) | lo;
}

__attribute__((always_inline)) static __inline void halt(void)
{
    __asm__ volatile("hlt");
}

__attribute__((always_inline)) static __inline int cli(void)
{
    uint64_t flags = 0;
    __asm__ volatile(
        "pushf\n\t"
        "popq %0\n\t"
        "cli\n\t"
        : "=r"(flags));

    return (flags & 0x200);
}

__attribute__((always_inline)) static __inline void sti(int state)
{
    if (state)
        __asm__ volatile("sti");
}

__attribute__((always_inline)) static __inline uint32_t popcnt64(uint64_t a)
{
    uint32_t r = 0;
    __asm__ volatile("popcntq %1,%0"
                     : "=r"(r)
                     : "rm"(a)
                     : "cc");
    return r;
}

__attribute__((always_inline)) static __inline uint32_t popcnt32(uint32_t a)
{
    uint32_t r = 0;
    __asm__ volatile("popcntd %1,%0"
                     : "=r"(r)
                     : "rm"(a)
                     : "cc");
    return r;
}

__attribute__((always_inline)) static __inline void pause(void)
{
    __asm__ volatile("pause");
}

#endif

#endif
