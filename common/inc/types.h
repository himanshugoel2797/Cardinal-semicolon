#ifndef CARDINAL_TYPES_H
#define CARDINAL_TYPES_H

#ifdef __cplusplus
extern "C"
{
#endif

#define S(x) #x
#define S_(x) S(x)
#define S__LINE__ S_(__LINE__)

#define LE_ENDIAN 1
#define GE_ENDIAN 2

#include S_(ISA_TYPES_H)
#include S_(PLATFORM_TYPES_H)

#include <cardinal/cs_error.h>

#define MAX(a, b)           \
  ({                        \
    __typeof__(a) _a = (a); \
    __typeof__(b) _b = (b); \
    _a > _b ? _a : _b;      \
  })

#define MIN(a, b)           \
  ({                        \
    __typeof__(a) _a = (a); \
    __typeof__(b) _b = (b); \
    _a < _b ? _a : _b;      \
  })

  int debug_handle_trap();

#define KiB(x) (x * 1024ull)
#define MiB(x) (KiB(1) * 1024ull * x)
#define GiB(x) (uint64_t)(MiB(1) * 1024ull * x)
#define TiB(x) (uint64_t)(GiB(1) * 1024ull * x)

// Durations expressed in NANOSECONDS, for the ns-based timer APIs
// (timer_busywait_ns / timer_wait / timer_timeout_start / task_sleep).
// Named SEC rather than S because S is the stringify macro above.
#define US(x) ((x) * 1000ull)
#define MS(x) (US(1) * 1000ull * (x))
#define SEC(x) (MS(1) * 1000ull * (x))

// Round `val` up to a multiple of `mult`; `mult` MUST be a power of two.
#define ALIGN_UP(val, mult) (((val) + ((mult) - 1)) & ~((__typeof__(val))(mult) - 1))

#define ALIGNED(x) __attribute__((aligned(x)))
#define UNUSED __attribute__((__unused__))
#define NONNULL
#define PUBLIC __attribute__((visibility("default")))
#define PRIVATE __attribute__((visibility("hidden")))
#define PURE __attribute__((pure))
#define CONST __attribute__((const))
#define IS_NULL(x) \
  if (!x)          \
  debug_handle_trap()

#define SECTION(x) __attribute__((section(x)))
#define PACKED __attribute__((packed))
#define NORETURN __attribute__((noreturn))
#define NAKED __attribute__((naked))
#define NULLABLE
#define NONNULL_RETURN __attribute__((returns_nonnull))
#define WEAK __attribute__((weak))

#ifdef __TINYC__
#define MUST_CHECK __attribute__((must_check))
#define INTERRUPT __attribute__((interrupt))
#define CARDINAL_EXPORT(name) __attribute__((export(name)))
#define CARDINAL_ENTRY __attribute__((entry))
#define PERCORE __percore
#else
#define MUST_CHECK __attribute__((warn_unused_result))
// Clang's x86 interrupt attribute only accepts a restricted handler signature;
// keep the host shim a no-op so OS headers stay portable across both builds.
#define INTERRUPT
#define CARDINAL_EXPORT(name) __attribute__((visibility("default")))
#define CARDINAL_ENTRY
#if defined(__x86_64__) || defined(__i386__)
#define PERCORE __seg_gs
#else
#define PERCORE
#endif
#endif

#if defined(__clang__) && !defined(__TINYC__) && \
    (defined(__x86_64__) || defined(__i386__))
// TinyCC recognizes these as built-in qualifiers (and rejects direct __user
// dereference); on x86 host Clang they are annotation-only address spaces.
#define __user __attribute__((address_space(1)))
#define __kernel __attribute__((address_space(2)))
#define __shared __attribute__((address_space(3)))
#define __dma __attribute__((address_space(4)))
#define __mmio __attribute__((address_space(5)))
#endif

#ifndef __ATOMIC_RELAXED
#define __ATOMIC_RELAXED 0
#endif
#ifndef __ATOMIC_CONSUME
#define __ATOMIC_CONSUME 1
#endif
#ifndef __ATOMIC_ACQUIRE
#define __ATOMIC_ACQUIRE 2
#endif
#ifndef __ATOMIC_RELEASE
#define __ATOMIC_RELEASE 3
#endif
#ifndef __ATOMIC_ACQ_REL
#define __ATOMIC_ACQ_REL 4
#endif
#ifndef __ATOMIC_SEQ_CST
#define __ATOMIC_SEQ_CST 5
#endif

#define NO_UBSAN __attribute__((no_sanitize("undefined")))

#define SWAP_ENDIAN_16(x) \
  (((x & 0xff00) >> 8) | ((x & 0x00ff) << 8))

#define SWAP_ENDIAN_32(x)                               \
  (((x & 0x000000ff) << 24) | ((x & 0x0000ff00) << 8) | \
   ((x & 0x00ff0000) >> 8) | ((x & 0xff000000) >> 24))
#define SWAP_ENDIAN_64(x) \
  ((SWAP_ENDIAN_32((x >> 32)) << 32) | (SWAP_ENDIAN_32(x & 0xFFFFFFFF)))

#define TO_LE_FRM_BE_64(x) SWAP_ENDIAN_64(x)
#define TO_LE_FRM_BE_32(x) SWAP_ENDIAN_32(x)
#define TO_LE_FRM_BE_16(x) SWAP_ENDIAN_16(x)

#define TO_BE_FRM_LE_64(x) SWAP_ENDIAN_64(x)
#define TO_BE_FRM_LE_32(x) SWAP_ENDIAN_32(x)
#define TO_BE_FRM_LE_16(x) SWAP_ENDIAN_16(x)

#if CUR_ENDIAN == LE_ENDIAN
#define TO_BE_64(x) SWAP_ENDIAN_64(x)
#define TO_BE_32(x) SWAP_ENDIAN_32(x)
#define TO_BE_16(x) SWAP_ENDIAN_16(x)

#define TO_LE_64(x) (x)
#define TO_LE_32(x) (x)
#define TO_LE_16(x) (x)
#else
#define TO_BE_64(x) (x)
#define TO_BE_32(x) (x)
#define TO_BE_16(x) (x)

#define TO_LE_64(x) SWAP_ENDIAN_64(x)
#define TO_LE_32(x) SWAP_ENDIAN_32(x)
#define TO_LE_16(x) SWAP_ENDIAN_16(x)
#endif

  int print_str(const char *s);
  void print_hexdump(void *buf, int sz);
#define DEBUG_ECHO(msg) print_str(__FILE__ "," S__LINE__ ":" msg "\r\n")
#define DEBUG_PRINT(msg) print_str(msg)

#if !defined(NDEBUG)
  // First set the trap message, then raise the trap
  void
  set_trap_str(const char *str);

#define WARN(msg) print_str(__FILE__ "," S__LINE__ ":" msg "\r\n")

#define PANIC(msg) \
  set_trap_str(__FILE__ "," S__LINE__ ":" msg "\r\n"), debug_handle_trap()

#define ASSERT(x, msg) \
  if (!(x))            \
  PANIC(msg)

#else
#define ASSERT(x, msg)
#define PANIC(msg) debug_handle_trap()
#endif /* end of include guard: _OS_TYPES_H_ */

#ifdef __cplusplus
}
#endif

#endif