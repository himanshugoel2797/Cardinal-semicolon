# Self-hosting without porting GCC/Clang

Branch: `selfhost-experiments` (based on `arch-rethink`).

## The problem

"Self-hosting" for Cardinal can mean several different things:

1. the OS can compile its own C sources and produce native binaries/modules;
2. a developer can write and build programs while running the OS;
3. the OS can run programs written in a portable language compiled elsewhere;
4. the OS has an extensible scripting/development environment for shell,
   configuration, and small tools.

Porting GCC or Clang to satisfy all of these is an enormous amount of baggage:
LLVM/Clang is millions of lines of C++, needs a C++ standard library, a large
libc/headers, an assembler and linker, a build system that can build itself, and
it creates a huge trusted/attack surface inside a security-oriented microkernel.
It also creates a permanent maintenance burden tracking upstream.

This branch instead prototypes three radically smaller approaches and measures
what each one can actually do inside Cardinal today. All three are real,
loadable CELF modules with in-OS SysTest suites, built by the normal
`./scripts/build.sh` flow.

## Measured results

| Approach | Module | Implementation | `.text` size | What runs on-device | Tests |
|---|---|---|---|---|---|
| A. Tiny native C compiler | `TinyCC.celf` | 6,481 lines C (`servers/TinyCC/src/tinycc.c`) + 1,542 lines boot assembler + 297 lines image linker + 291 lines selfhost runtime/driver/probe | 123.4 KiB compiler-core `.text` + 29.7 KiB boot assembler (module includes embedded bootstrap/kernel source) | Parses a practical C subset (structs/unions/bitfields/packed structs/flexible array members/forward decls, typedefs, enums, switch, goto, function pointers, designated initializers, static locals, function-like/variadic macros, `#`/`##`, `#if` expressions, `#include`/`#pragma once`, `_Bool`/unsigned/short semantics, prototypes, qualifiers/attributes/`_Alignof`/`_Alignas`/`typeof`, `_Static_assert`, `_Generic`, `__builtin_offsetof`/`__builtin_expect`, up to 16 args/params), emits x86-64 ELF `ET_EXEC` directly (no assembler/linker), images accepted by `user_elf_load()`, generated code executed natively in-OS and as a ring-3 user task; **on-device two-stage bootstrap**: stage-1 compiles stage-2, stage-2 compiles stage-3, stage-3 compiles a probe program; **kernel compilation + boot image**: compiles the real `kernel/src` + `platform/x86_64/pc` + `common/src` amalgamation on-device with OS headers, intrinsics and `.bss`, and builds a bootable ELF image; a TinyCC-built kernel image boots the full OS and passes the in-OS test suite | 32 |
| B. Host Clang -> wasm32 + in-OS interpreter | `WasmVM.celf` | ~1.6k lines C (`servers/WasmVM/src/wasmvm.c`) | 36.0 KiB | Loads wasm32 modules produced by the existing host Clang (including explicit host imports), interprets i32/i64 control flow (incl. `br_table`), calls, globals, tables/`call_indirect`, linear memory/data segments, `memory.size`/`grow` | 5 |
| C. Extensible Forth runtime | `Forth.celf` | 830 lines C (`servers/Forth/src/forth.c` + `main.c`) | 22.6 KiB | Interactive/scripted stack language with colon definitions, recursion, compile-time control flow, variables/constants/create, stack words (`2dup`/`2drop`/`2swap`/`pick`), memory, `."` string output, `words`, and a cmdline-gated (`cardinal.forth`) COM1 serial REPL | 5 |

For scale: these implementations together are roughly 8,700 lines of C
(TinyCC compiler core 123.4 KiB `.text`, WasmVM 36.0 KiB, Forth 22.6 KiB). A
Clang/LLVM port is measured in millions of lines and hundreds of megabytes,
before libc/binutils.

All tests run in the normal in-OS suite (`cardinal.test`): as of this branch
the suite is **197 tests, 0 failed** under KVM and TCG.

---

## Approach A: TinyCC -- a tiny on-device native C compiler

Location: `servers/TinyCC/` (`inc/tinycc.h`, `inc/tinycc_rt.h`,
`inc/tinycc_selfhost.h`, `src/tinycc.c`, `src/tests.c`, `selfhost/runtime.c`,
`selfhost/driver.c`, `selfhost/probe.c`).

### Design

`TinyCC` is a single-pass recursive-descent compiler with a direct x86-64
machine-code emitter and its own ELF writer. It deliberately has **no
assembler, no linker, no external headers, and no libc dependency**:

- Lexer + parser for a practical C subset.
- Type system: `char` (1), `short` (2), `int` (4), `long`/`long long` (8),
  signed/unsigned variants, `_Bool` (normalized 0/1), `void`, pointers,
  multi-dimensional arrays,
  `struct`/`union` (including integer bitfields and `__attribute__((packed))`),
  `typedef`, `enum`, function pointer types.
- Globals (constant, string, function-address, and brace/designated initializer
  lists), string literals, local variables/arrays/structs, functions with up to
  16 arguments (first 6 SysV registers + stack args), function
  pointers/indirect calls.
- Statements: blocks, declarations, `if`/`else`, `while`, `do`/`while`, `for`,
  `switch`/`case`/`default`, `return`, `break`, `continue`, `;`.
- Expressions: assignment and compound assignment, prefix/postfix `++`/`--`,
  arithmetic, bitwise, shifts, comparisons, short-circuit `&&`/`||`, ternary,
  comma, casts, `sizeof`, array indexing, address-of/deref, `.`/`->` member
  access (including bitfield read/write/compound/inc/dec), function calls,
  struct copy assignment.
- `static` local variables (backed by unique globals), `restrict`/inline/
  `__attribute__((...))`/`_Alignas` qualifiers, `_Alignof`/`alignof` and
  `typeof`/`__typeof__`, object-like and function-like
  `#define`/`#undef` (up to 8 params, variadic `...`/`__VA_ARGS__`, `#x`
  stringize, `##` token paste, `#line`, nested expansion), predefined
  `__LINE__`/`__FILE__`,
  conditional `#ifdef`/`#ifndef`/`#if`/`#elif`/`#else`/`#endif` with a full
  `#if` expression evaluator (`defined()`, arithmetic/bitwise/comparison/logical
  operators, character literals, parentheses, ternary), `#error`/`#warning`/`#pragma` (incl.
  `#pragma once`), and `#include` handled during preprocessing via a
  host/module-supplied resolver callback (`tinycc_compile_ex`), sharing
  macros/conditionals and skipping includes in inactive branches.
- `_Static_assert`/`static_assert`, forward struct declarations (`struct B;`
  before pointers to it / later completion), and `__builtin_offsetof`/
  `__builtin_expect`/`__builtin_unreachable` intrinsics.
- `goto`/labels with per-function resolution and undefined-label errors.
- `__syscall(num, a1..a5)` intrinsic emits the Cardinal user syscall ABI, so
  compiled programs can call kernel services (e.g. the debug-write syscall).
- Emits an ELF `ET_EXEC` with `.text` and `.data` sections (page-separated so
  the kernel's `user_elf_load()` applies executable vs writable permissions),
  plus a `_start` stub that calls `main` and ends the task through the syscall
  ABI.
- Also supports compiling at an explicit `.text` base, which the tests use to
  map the emitted text/data as kernel RWX pages and execute generated code
  directly in-OS.

API (`tinycc.h`):

```c
int tinycc_compile(const char *src, tinycc_result_t *out);
int tinycc_compile_at(const char *src, uint64_t text_base, tinycc_result_t *out);
void tinycc_result_free(tinycc_result_t *res);
int tinycc_find_symbol(const tinycc_result_t *res, const char *name,
                       uint64_t *addr, uint64_t *size, int *kind);
```

The result carries the ELF image, section metadata, and a symbol table
(function/global addresses) so a loader or shell can resolve entry points and
globals.

For self-compilation, `tinycc.c` includes the freestanding `tinycc_rt.h`
instead of libc headers. `selfhost/runtime.c` implements the small libc subset
TinyCC uses (malloc/realloc/free, mem*/str* helpers) over a fixed 32 MiB heap
mapped by the bootstrap test; `selfhost/driver.c` is the stage-2 driver that
compiles embedded compiler sources into a stage-3 ELF; `selfhost/probe.c` is
the tiny driver linked into stage-3. `scripts/gen-tinycc-selfhost.py` generates
the embedded source blob at build time (build products, not checked in).
`scripts/gen-tinycc-kernel.py` similarly embeds the real kernel/common C
amalgamation plus its header map for the `kernel_compile` test.

To compile the kernel C sources, TinyCC now also handles the kernel dialect:
backslash-newline splicing and macro-expanded `#include` (including argument
prescan), `long int` spellings, abstract function-pointer types in casts,
prototypes after definitions, explicit `__atomic_*` intrinsics (the `_Atomic`
qualifier is intentionally rejected by the reduced kernel C spec), `.bss` NOBITS emission
for zero-initialized globals, a predefined `__TINYC__` macro, and x86 intrinsics
for the OS's low-level helpers (`__builtin_outb`/`inb`/`outw`/`inw`/`outl`/
`inl`, `wrmsr`/`rdmsr`, `halt`, `cli`/`sti`, `pause`, `popcnt*`,
`__sync_lock_test_and_set`/`__sync_lock_release`/`__sync_synchronize`). The OS
side keeps its inline assembly for Clang but `native.h` has a `__TINYC__` branch
mapping those helpers to the intrinsics; `local_spinlock.h` uses `pause()`,
`main.c` uses `cli(); halt();`, and the multiboot2 anonymous union was named so
it is parseable by the subset.

### Verified in-OS

`TinyCC.*` SysTest cases (32) compile on-device and execute the emitted native
code:

- `add_main`: `int add(int,int)` + `main` returns 42.
- `recursion_loop_globals`: recursive `fib(10)`, `for` loop `sum(10)`, mutable
  global -> 117.
- `arrays_pointers_strings`: global `char msg[]`, global `int arr[4]`,
  pointer/array indexing and string walk -> 844.
- `control_flow_ops`: `while`/`continue`/`break`, ternary, shifts, bitwise,
  short-circuit logic -> 112.
- `increment_char_cast`: char array stores, `i++`/`++a`, char/pointer casts -> 16.
- `elf_loader_accepts_image`: compiles with default user base `0x400000`,
  creates a real `task_permissions_none` task and loads the image through
  `user_elf_load()` (entry point matches).
- `structs_typedefs_enums_switch`: `typedef struct`, self-referential linked
  struct, `->`, enum constants, `switch`/fallthrough/default, non-power-of-two
  struct array scaling, struct copy assignment, `do`/`while`, `long long`,
  `unsigned`, `__builtin_offsetof` and `__builtin_expect` -> 169.
- `function_pointers`: function-pointer typedef, direct/indirect calls through
  locals, parameters and a global function-pointer initializer -> 72.
- `initializer_lists`: local/global array and struct brace initializers, nested
  arrays, pointer arrays, string arrays -> 611.
- `preprocessor`: object-like, function-like and variadic macros (nested
  args/calls, `__VA_ARGS__`, `#x` stringize, `##` token paste),
  `__LINE__`/`__FILE__`, `#line`, redefinition, strings left untouched,
  `#undef`,
  `#ifdef`/`#ifndef`/`#if`/`#elif`/`#else`/`#endif`, `defined()` and expression
  evaluation (`#if defined(A) && (A == 1)` and character literals), `_Static_assert`/`#error`/`#pragma`,
  non-invocation fallback, rejected `#include` without a resolver and
  unterminated conditionals.
- `static_locals`: persistent function-local scalars and arrays -> 136.
- `goto_labels`: backward/forward `goto` loop -> 10 and undefined-label error.
- `includes`: virtual `#include "..."`/`<...>` resolver callback with nested
  include, macro sharing across headers and execution of the resulting program
  (-> 16), inactive-branch includes skipped (`#if 0 #include "missing"`), active
  conditional include (`-> 10`), `#pragma once` include guard, plus
  missing-include error.
- `unsigned_semantics`: unsigned compare/div/mod/right-shift, zero-extension of
  `unsigned char`/`int` casts and loads -> 31.
- `short_types`: 16-bit signed/unsigned loads/stores/casts and `sizeof(short)` -> 31.
- `many_args`: 8-parameter function called directly and through a function
  pointer (stack arguments + caller cleanup) -> 41.
- `prototypes_string_concat`: unnamed-parameter prototype + definition, adjacent
  string literal concatenation -> 43.
- `bitfields`: packed unsigned/signed bitfields, signed extraction, assignment,
  wrapping compound assignment, postfix/prefix inc/dec, normal member after
  bitfields, and local/global struct initializers -> 182581.
- `designated_initializers`: local/global `.field =` struct and `[index] =`
  array designators with zero-fill of omitted elements -> 153.
- `qualifiers_attributes`: `__attribute__((...))` on function/global
  declarations, `restrict` pointer qualifiers, `typeof`, `_Alignof` and
  `_Alignas` -> 60.
- `forward_structs`: forward-declared mutually-referential structs through
  pointers -> 10.
- `unions`: union member overlap, byte-array aliasing, global designated union
  initializer and `sizeof(union)` -> 18.
- `language_edge_cases`: short-circuit side effects, comma operator, pointer
  difference, array decay, nested loop/switch break/continue -> 23.
- `bool_type`: `_Bool` assignment/cast/global/initializer normalization and
  `sizeof(_Bool)` -> 5.
- `packed_structs`: `__attribute__((packed))` before/after body, offsets and
  sizes -> 14.
- `flexible_array_member`: C99 trailing `char data[]` member, `sizeof` and
  `__builtin_offsetof` -> 73.
- `generic_selection`: `_Generic` type dispatch over int/char/long/short and
  default -> 4321.
- `user_task_executes_compiled_elf`: compiles a prime-summation program
  (structs, loops, recursion-free helpers, switch, global pointer, `__syscall`)
  on-device, maps a result page into a fresh `task_permissions_none` address
  space, starts the ELF in ring 3, verifies it wrote `1060` (sum of primes below
  100) to the mapped page, and its debug-write syscall prints
  `TINYCC-RING3-OK` to the serial log.
- `char_escapes`: verifies `\a`/`\b`/`\f`/`\v`/`\?`, octal and hex character
  escapes compile and evaluate correctly.
- `kernel_compile`: compiles the generated amalgamation of the real kernel C
  sources (`kernel/src`, `platform/x86_64/pc`, `common/src`) with the real OS
  headers on-device. It verifies ELF symbols (`main`, `elf_load`,
  `ParseAndSaveBootInformation`, `bootstrap_malloc`, `memset`, `itoa`) and
  checks that the 128 MiB `bootstrap_alloc_area` lands in a compact `.bss`
  section rather than bloating the ELF file. It then runs the shared kernel
  image linker to emit a bootable ELF image and verifies its entry point,
  program-header count, patched main address and `.bss` end symbol.
- `selfhost_bootstrap`: compiles the embedded stage-2 compiler source on-device
  with stage-1, maps its heap/output regions, loads and runs stage-2 as a
  `task_permissions_none` ring-3 task. Stage-2 compiles the embedded compiler
  core + probe into a stage-3 ELF in the shared output region. The test copies
  that ELF, loads and runs stage-3 in another user task, and verifies stage-3
  compiles a small program successfully (`TINYCC-SELFHOST-OK`).
- `error_reporting`: undefined identifiers and syntax errors fail cleanly with
  an error message instead of crashing.

### Limitations / honest gaps

This is intentionally a subset, not C11: no floating point, no variadic
function definitions/`va_list`, no compound literals, and at most 16
arguments/parameters. Function-like variadic macros, stringize and token paste
are supported.
Unsigned arithmetic is evaluated in 64-bit cells (no strict 32-bit wrap on
intermediate expressions), though loads/stores/casts truncate/zero-extend.
There is no OS filesystem integration for `#include` yet (it uses a callback);
the bootstrap embeds its source and headers.
Globals need constant/string/list initializers; forward global types are assumed
`long` until declared.

### Self-compilation bootstrap (verified)

The classic tiny-compiler bootstrap now works **on-device**, with host Clang
needed only once to build the stage-1 `TinyCC.celf` module:

1. Stage-1 (`TinyCC.celf`, compiled by host Clang) contains the generated
   stage-2 source blob and compiles it with the on-device TinyCC parser/codegen.
2. The test loads stage-2 as a ring-3 user task with a mapped heap. Stage-2
   compiles the embedded runtime + `tinycc.c` + `probe.c` into a stage-3 ELF
   and leaves it in a mapped output region.
3. The test loads and runs stage-3 as another ring-3 task. Stage-3 is a
   TinyCC-generated TinyCC that compiles a probe program and reports success
   through the shared result page.

Changes that made the compiler self-compilable: a freestanding
`tinycc_rt.h`/runtime (no libc headers in `tinycc.c`), pointer-based
`tok_push` (the subset does not pass structs by value), constant-expression
array sizes, incomplete-array list initializers, and complete C character
escapes in the lexer (notably `\f`/`\v`, which the compiler's own lexer uses).

Remaining work for a fully self-sustaining toolchain: filesystem-backed
headers/sources (CoreStorage/cardfs) so each stage can read the previous
stage's source without an embedded blob, and an optional relocatable
object/linker path for separate compilation. Whole-program compilation and
direct ELF emission already avoid needing an assembler/linker.

### Kernel image linking and boot (verified)

`servers/TinyCC/src/mini_asm.c` is a focused GAS-subset assembler for
`boot.S` and `trampoline.S` (conditionals, `.set`, `.section`,
`.code16/32/64`, `.long/.word/.byte/.align/.skip`, labels/expressions and the
~20 mnemonics those files use). It is two-pass with relocations and reproduces
the 411-byte boot blob and 238-byte trampoline blob byte-for-byte (with
relocations for `main`, `tramp_stack` and `smp_bootstrap`).

`servers/TinyCC/src/kernel_image.c` is a tiny image linker shared by the
on-device test and the host build tool. It takes the TinyCC-compiled kernel
result plus the assembled boot/trampoline stubs and emits an ELF64 image with:

- six loadable program headers (boot code/stack at `0x100000`, trampoline code
  at `0xf000`, trampoline stack at `0x10000`, kernel `.text` at
  `0xffffffff80200000`, `.data` and a NOBITS `.bss` segment);
- `.symtab`/`.strtab` built from TinyCC's result symbols, with kernel weak
  symbols marked `STB_WEAK` so module overrides (e.g. SysMemory's `malloc`)
  work;
- applies the assembler relocations for the boot stub's `main` jump, the
  trampoline's `tramp_stack` and `smp_bootstrap` absolute references, and
  patches the `tinycc_kernel_end_phys` sentinel used by the TinyCC branch of
  `multiboot2.c`;
- correct section headers for GRUB and the kernel's own symbol/ELF loader.

`scripts/gen-tinycc-kernel.py` embeds the boot/trampoline `.S` source text (no
prebuilt binary blobs). The on-device `kernel_compile` test assembles the stubs
and builds the image in memory; the host tool `utils/tinycc_kernel_image` uses
the same `mini_asm.c` + `kernel_image.c` to produce
`build/kernel/kernel-tinycc.bin`:

```sh
cmake --build build --target tinycc-kernel-image
# or: ./scripts/build-tinycc-kernel.sh
```

A QEMU boot of an ISO with `build/kernel/kernel-tinycc.bin` replacing
`kernel.bin` boots the full OS and passes the complete in-OS suite
(**197 tests, 0 failed** under KVM and TCG). The kernel C is compiled by
TinyCC and the boot/trampoline stubs are assembled by the in-tree mini
assembler; no host assembler is involved.

Remaining work for a fully self-sustaining toolchain: filesystem-backed
headers/sources (CoreStorage/cardfs) so each stage can read the previous
stage's source without an embedded blob, and an optional relocatable
object/linker path for separate compilation.

### Microkernel C dialect (TinyCC)

The compiler keeps its freestanding C subset but adds a small,
capability-oriented dialect for the microkernel (implemented in
`servers/TinyCC/src/tinycc.c`):

- **Stack canaries:** non-naked TinyCC functions with a stack frame store a
  per-function canary at `-8(%rbp)` (derived from text base and function
  offset), check it on every return path before restoring `rbp`, and execute
  `ud2` on mismatch (kernel/user exception -> panic/kill).
- **Capability handles as a type:** `__cap` qualifies a 64-bit integer type
  (e.g. `typedef __cap uint64_t ipc_cap_t;` in `SysIPC/ipc.h` under TinyCC;
  host Clang defines `ipc_cap_t` as a plain `uint64_t`). Capability values have
  the same representation/codegen as integers, but under TinyCC implicit
  conversions between capabilities and integers/pointers are rejected in
  assignments, initializers, returns, arguments and comparisons; explicit
  casts remain the escape hatch. `__must_check` /
  `__attribute__((must_check))` diagnoses a discarded call result. Checks are
  syntactic: direct calls with known parameter types, assignments, returns and
  initializers are checked; indirect function-pointer calls and calls without a
  prototype are not type-checked for capability arguments.
- **Real declaration attributes:** `weak`, `visibility("default|hidden|internal|protected")`,
  `section("name")`, `aligned(N)`, `naked`, `interrupt`, `export("name")`,
  `entry`, `packed`, `noreturn`, `must_check`. Function and data symbols are
  grouped into their requested ELF sections (custom `.text`/`.data`/`.bss`
  sections are emitted in the direct ELF writer), alignment is honored in
  data layout, `naked` omits prologue/epilogue, `interrupt` saves all GPRs
  and returns with `iretq`, `entry` selects the image entry point, and
  `weak`/`visibility`/`export` metadata flows into the kernel image symbol
  table (export names become the exported ELF symbol names).
- **Atomics and barriers:** `__atomic_load_n`, `__atomic_store_n`,
  `__atomic_exchange_n`, `__atomic_fetch_{add,sub,and,or,xor}`,
  `__atomic_{add,sub}_fetch`, `__atomic_compare_exchange_n`,
  `__atomic_thread_fence`, `__atomic_signal_fence`, `__sync_bool_compare_and_swap`,
  `__sync_val_compare_and_swap`, plus existing `__sync_*` helpers and
  `__barrier()`. Operations cover 1/2/4/8-byte objects using x86-64
  `lock cmpxchg`/`xchg` loops with the requested memory-order fences;
  `__ATOMIC_*` constants are predefined.
- **Per-core/TLS addressing:** `__percore`, `__thread`, `_Thread_local` and
  `__seg_gs` (the existing `TLS` macro) map to GS-relative (`%gs:`) accesses,
  including arrays, struct members and atomic operations. File-scope per-core
  globals are assigned offsets in a `.percore` area and reported via
  `tinycc_result_t.percore_len` / `tinycc_kernel_image_info_t.percore_len`.
  The runtime must reserve that many bytes at the start of the GS block before
  using static per-core globals (`mp_tls_alloc` currently starts at offset 0).
- **Address-space annotations:** `__user`, `__kernel`, `__shared`, `__dma`,
  `__mmio` are parsed as qualifiers and preserved in type metadata. Direct
  dereference of `__user` pointers is rejected, implicit conversions between
  address-space pointers (including pointer<->integer, multi-level pointers
  and conditional expressions) are diagnosed, and explicit casts from an
  address-space pointer to an ordinary pointer/integer are rejected; audited
  extraction goes through `__builtin_addrspace_raw()`. Atomic/MMIO intrinsics
  reject `__user` pointers. `__mmio` regions use the narrow
  `__builtin_mmio_{read,write}{8,16,32,64}` intrinsics. Existing privileged
  intrinsics (`__syscall`, port I/O, MSR, cli/sti, halt, pause, popcnt) are
  unchanged.
- **Review/test hardening:** the host suite now covers lexer/parser/
  preprocessor, ABI/codegen, dialect/address spaces/atomics, stack canaries,
  error paths, ELF output and the kernel image builder. Review fixes include
  bounds-checked local/global string initializers (no stack overrun or fixed
  array shrinking), proper union/packed/aligned sizes and member alignment,
  unnamed bitfields, 2-byte global initializers, `sizeof("literal")`,
  signed-shift/cast constant evaluation, 16-byte stack alignment at direct and
  indirect call sites, result normalization at calls/returns/assignments,
  GS-relative per-core fixes (CAS expected pointer, struct copies, array
  member decay, `__sync_lock_*` width/GS), and kernel-image validation
  (entry/relocation/symbol/layout checks, boot stack split out of the
  executable segment, accurate `.multiboot`/`.trampoline_data` section
  headers, strict assembler encoding/bounds/convergence errors). Remaining
  known gaps: `_Atomic` is rejected in favor of explicit `__atomic_*`/`__sync_*`
  intrinsics (see `docs/architecture/reduced-kernel-c-and-wasm-services.md`),
  call arity/type checks are still
  partial (especially indirect calls), integer literal suffixes/octal and full
  C integer-promotion rules are incomplete, stack canaries are deterministic
  compile-time values, and the 4 KiB boot scratch page remains W+X because
  boot.S stores its temporary multiboot words there.
- **IDL/SysIPC extensions:** `dispatchgen.py` accepts `cap` fields (mapped to
  `ipc_cap_t`), `oneway` operations (no reply struct; generated stubs call
  `ipc_call_oneway`; dispatch entry `rep_size = 0`), and `shared bytes`
  fields backed by real page-backed region capabilities
  (`ipc_region_create`/`ipc_region_map`/`ipc_region_cap_validate`), mapped
  into the kernel with `vmem_map` and freed on owner-capability release.
  Generated client stubs and server wrappers enforce `len <= max_len`,
  IDL bounds, and `ipc_region_cap_validate(cap, max_len)` in both directions.
  Generated headers emit `_Static_assert` checks for every request/reply
  struct's size and alignment, and `in cap` fields are validated with
  `ipc_cap_is_valid()` before a handler runs. SysIPC runtime APIs and
  generated client stubs that return `cs_error`/capabilities are marked
  `MUST_CHECK` (host compilers map this to `warn_unused_result`). `cap`
  fields remain opaque handles today: ownership validation is implemented,
  while grant/translation semantics are future work.
- **Explicit freestanding module rules:** no libc, constructors/destructors,
  dynamic loader, RTTI/exceptions or ambient global registries; module entry
  and exports are explicit (`module_init` plus `__attribute__((entry))` /
  `__attribute__((export("name")))`, with `CARDINAL_ENTRY`/`CARDINAL_EXPORT`
  convenience macros), and the compiler emits whole-program ELF images
  directly. `__user` dereference rejection, `INTERRUPT` codegen and `__cap`
  type checking are TinyCC-side rules; host Clang builds see annotation-only
  shims. Module and user-image loading now verify the CELF HMAC signature
  (`VerifyModuleWithKeys`) against keys generated from `KMOD_HMAC_Key.txt` /
  `SERV_HMAC_Key.txt` before mapping anything; a tampered module panics.
- **Runtime concurrency tests:** `SysTaskMgr.smp_atomics_spinlock_stress`
  runs on every online core, hammering a shared atomic counter and a
  spinlock-protected counter and checking exact totals at an SMP barrier.

Host tests cover the type rules, attributes/ELF sections, qualifiers,
per-core metadata and intrinsic compilation; in-OS SysTest covers naked
functions, capability values, atomic operations across all widths, MMIO
intrinsics, and real GS-relative per-core loads/stores, plus generated
SysIPC oneway/cap/shared-buffer dispatch.

---

## Approach B: Host Clang -> wasm32 + WasmVM in-OS interpreter

Location: `servers/WasmVM/` (`inc/wasmvm.h`, `src/wasmvm.c`, `src/tests.c`,
`testdata/prog.c`, `tools/wasm/embed.py`).

### Design

The existing host Clang already knows how to target `wasm32`. We use it as a
cross-compiler for C (no new compiler port):

```sh
clang --target=wasm32 -nostdlib -O1 -Wl,--no-entry -Wl,--export-all prog.c -o prog.wasm
```

The OS ships only a small interpreter (~1.4k lines C):

- Parses wasm binary sections: type, function, table, memory, global, export,
  start, element, code, data (custom sections ignored, imports rejected so
  modules are freestanding).
- Precomputes block/loop/if matching at load time.
- Interprets an MVP subset: `block`/`loop`/`if`/`else`/`end`/`br`/`br_if`/
  `br_table`/`return`, `call`/`call_indirect`, locals/globals, `select`, `drop`,
  i32/i64 constants, comparisons, arithmetic/division/remainder, bitwise,
  shifts/rotates, sign-extension, `i32.wrap_i64`, `i64.extend_i32_s/u`, loads
  and stores of 8/16/32/64-bit widths, `memory.size`/`memory.grow`, data
  segments, and function tables via element segments.
- Bounds-checks linear memory, table indices, stack, locals, and recursion depth;
  malformed modules and traps return errors cleanly.
- Exposes `wasm_load`, `wasm_call(export_name, args...)`, `wasm_memory`,
  `wasm_free`.

The CMake target builds the test fixture with host Clang's wasm32 target and
embeds it as a C header via `tools/wasm/embed.py`, so the in-OS test uses a
real Clang-produced wasm module, not hand-written bytes.

### Verified in-OS

Fixture `testdata/prog.c` includes globals, static data, arrays, strings, loops,
recursion, `select`, memory loads/stores, and function-pointer dispatch:

- `add(40,2) = 42`, `fib(10) = 55`, `sum(10) = 55`
- `strings() = 844` (array writes + string byte loads)
- `ops(-3) = 112` (control flow, shifts, bitwise, short-circuit)
- `main(0,0) = 117` (global store + calls)
- `indirect(0,41) = 42`, `indirect(1,21) = 42` (`table`/`element`/
  `call_indirect`)
- `sw(2)=30`, `sw(9)=50` (switch), plus a second `-O0` fixture exercising
  `br_table`, unoptimized globals/stack code and the same call/memory paths.
- Memory/data check: 2 pages (128 KiB), data segment contains `"cardinal"` at
  offset 1024; `memory.size()=2`, `memory.grow(1)` returns 2 and grows to 3
  pages (192 KiB).
- Bad magic / truncated module / missing export / wrong arg count are rejected
  cleanly.

### Limitations / roadmap

- i32/i64 only (no f32/f64, SIMD, threads, GC, exceptions, bulk-memory ops).
- Interpreter speed, not native; good for portability/sandboxing and medium
  workloads, not drivers or hot loops.
- No WASI/imports yet. Next step would be a small host-import table mapping
  WASI-like calls (console, clock, files via CoreStorage) to Cardinal IPC.
- Later a baseline JIT or AOT translator could reuse TinyCC's emitter style to
  turn wasm functions into native x86-64 while keeping the same compiler
  frontend and security model.

---

## Approach C: Forth runtime -- tiny extensible on-device environment

Location: `servers/Forth/` (`inc/forth.h`, `src/forth.c`, `src/tests.c`).

### Design

A ~800-line Forth with a cell stack, return stack, dictionary, data space, and
a threaded-code colon compiler:

- Builtins for stack manipulation, arithmetic, comparisons, bitwise ops,
  memory (`@ ! +! c@ c!`), output (`emit . .s cr space`), return stack, and data
  space (`here , allot`).
- Interpreter and colon compiler: `: ... ;`, `variable`, `create`, `constant`,
  `words`, numbers (decimal/hex/negative), `\` and `( ... )` comments.
- Compile-time control words: `if`/`else`/`then`, `begin`/`until`/`again`,
  `begin`/`while`/`repeat`, with unmatched-structure detection.
- Recursion, runtime bounds checks, and clean error reporting.
- API: `forth_create/destroy`, `forth_eval`, `forth_depth/pop`,
  `forth_output`, `forth_error`.
- Interactive serial REPL (`servers/Forth/src/main.c`): when the kernel cmdline
  contains `cardinal.forth`, a kernel task polls COM1, echoes input, evaluates
  each line with a persistent Forth instance and prints output/errors. This
  gives an on-device interactive development environment without a native
  compiler port.

### Verified in-OS

`Forth.*` tests evaluate source strings and check stack/output:

- arithmetic/hex/shift/bitwise and return stack (`5 >r r@ r> + .` -> 10)
- colon definitions and recursion (`square`, recursive `fact(6)` -> 720)
- `begin/until`, `begin/while/repeat` loops
- variables, `create`/`,` data fields, constants, memory, `emit`/`cr`, `.s`,
  `." ..."` string output, `words`
- errors: divide-by-zero, undefined words, unmatched control structures
- interactive REPL over QEMU's Unix-socket serial link (`cardinal.forth` ISO,
  `scripts/run-forth-qemu.py`): arithmetic (`20`), colon words (`49`),
  recursion (`720`), variables (`42`), `emit` (`AB`), `."` string output
  (`hello-forth`), and error reporting all verified end-to-end

### Limitations / roadmap

- Not a native-code compiler; words are threaded bytecode, so it is for
  scripting/shell/config/small tools, not drivers or compute-heavy apps.
- Serial REPL exists (COM1, gated by `cardinal.forth`); display/framebuffer
  console and CoreStorage file access are not wired yet.
- Forth is traditionally self-hosting via a metacompiler: the next experiment
  would be to add defining words/immediate words and a save/load image format,
  letting Forth extend its own compiler at runtime.

---

## OS changes made to support on-device execution

While testing the TinyCC ring-3 path we found and fixed a real user-syscall
bug and added the minimal service needed for compiled programs to produce
observable output:

- **Syscall dispatch table indexing fix** (`SysUser/src/platform/x86_64/syscall.c`):
  the entry path loaded `syscall_set_table[0]` and then indexed *that* by the
  set number, so every syscall through set 0 resolved to `syscall_funcs[set]`
  instead of `syscall_funcs[number]` (returning CS_UNKN for normal calls). It
  now loads `syscall_set_table[r13]` directly with a GS-relative indexed load.
- **Syscall numbers aligned** (`libs/syscalls/cs_syscall.h`): constants now match
  SysTaskMgr's registrations (nanosleep=1, task_map=2..task_end=7,
  openspecialset=8, write=9).
- **`CS_SYSCALL_WRITE` (9)** (`SysTaskMgr`): a bounded (<=1 KiB) debug-serial
  write syscall for user tasks. It validates the user range and, under SMAP,
  copies through the page's physical alias rather than dereferencing user
  memory in ring 0.
- **Real `nanosleep`**: the syscall now calls `task_sleep(task_current(), ns)`
  instead of returning immediately.
- **TinyCC `__syscall` intrinsic**: emits the user syscall ABI (set 0 in r13,
  number in r12, args rdi/rsi/rdx/r10/r8), used by the ring-3 test to print
  `TINYCC-RING3-OK` and verify the syscall return value.

---

## Other approaches considered (not implemented here)

1. **Tiny C interpreter** (no codegen): parse and evaluate a C subset directly.
   Simpler than TinyCC (no ELF/machine code) and useful for configuration/
   scripting, but much slower and still needs a parser; shares most frontend
   work with TinyCC.
2. **Self-hosting bootstrap compiler** (T3X / c4 / M2-Planet style): a tiny
   compiler written in its own tiny language, bootstrapped once on the host.
   This is the most literal route to "the OS compiles itself" with low baggage,
   but usually needs an assembler/linker or a direct-ELF backend like TinyCC's;
   TinyCC already demonstrates the direct-ELF part.
3. **Split toolchain / on-device assembler+linker**: keep Clang on the host to
   emit assembly or a simple IR, and ship only an assembler/linker on-device.
   Less baggage than a compiler port, but still requires a host at build time
   and does not let the OS build itself independently.
4. **Wasm AOT/JIT**: use Clang's wasm32 output as the portable frontend, then
   translate wasm to native x86-64 on-device. Combines Approach A's native
   execution with Approach B's existing compiler frontend; a strong follow-up
   if WasmVM is chosen as the primary portable app format.

## Recommendation

These are complementary, not mutually exclusive:

- Keep host Clang/lld for kernel, core servers and drivers (build-time only).
- Use **TinyCC** as the primary on-device native path for user programs,
  optional modules, and kernel C; it produces native ELF with no host compiler,
  completes an on-device two-stage self-compilation bootstrap, and builds a
  bootable kernel image from TinyCC-compiled kernel C.
- Use **WasmVM** for portable/sandboxed applications and as a safe execution
  target when a native compiler is not desired; it leverages the existing host
  Clang with only ~31 KiB of trusted interpreter code in the OS.
- Use **Forth** (or a tiny shell built on it) for interactive/scripted system
  tasks, configuration, and bring-up experiments; it is the smallest and most
  extensible runtime at ~20 KiB.

If the goal is specifically "OS builds its own C code on-device with no GCC/
Clang port", pursue TinyCC; its on-device bootstrap and bootable TinyCC-built
kernel image already work, with filesystem-backed sources and broader C
coverage as the next steps. If the
goal is "run C-authored apps on-device with minimal trusted code and maximum
portability", pursue WasmVM.

## Verification commands

```sh
# host tests (incl. TinyCC/WasmVM/Forth checks; 1991 checks) + dispatchgen
./scripts/run-tests.sh
python3 tools/dispatchgen/tests/test_dispatchgen.py

# build + in-OS test ISO (includes TinyCC/WasmVM/Forth suites)
source ./scripts/devenv/activate.sh
./scripts/build.sh
cmake --build build --target image test-image

# Build a bootable kernel image whose C is compiled by TinyCC
cmake --build build --target tinycc-kernel-image

# QEMU KVM (or ACCEL=tcg on machines without KVM)
./scripts/run-tests-qemu.sh

# Interactive Forth REPL ISO over QEMU serial socket
cmake --build build --target forth-image
ACCEL=kvm ./scripts/run-forth-qemu.py
```

Expected in-OS result: `[SysTest] ============ 197 tests, 0 failed ============`
and `TINYCC-SELFHOST-OK` in the serial log.
Expected Forth REPL result: `[run-forth] RESULT: PASS`.
