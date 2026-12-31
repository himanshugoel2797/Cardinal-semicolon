# Reduced kernel C and Wasm services

Status: architecture decision + first experiment. This narrows the native C
compiler surface to what the kernel, boot path, and hardware-facing drivers
need, and moves microkernel services toward a sandboxed Wasm bytecode VM.

See also:

- `docs/architecture/microkernel-transition.md` — capability/IPC migration plan
- `docs/architecture/self-hosting-approaches.md` — TinyCC self-hosting details
- `servers/WasmVM/` — in-OS WebAssembly MVP interpreter and fixtures
- `servers/TinyCC/` — native kernel C compiler

## 1. Scope split

| Layer | Language / runtime | Trust boundary |
|---|---|---|
| Boot, paging, interrupts, SMP, scheduler, memory, IPC, capabilities | Cardinal Kernel C -> native x86-64 ELF | Trusted kernel |
| Hardware drivers (MMIO/DMA/IRQ/port I/O/MSR) | Cardinal Kernel C + isolated platform asm / host-Clang modules | Trusted native module (signed, eventually capability-granted) |
| Microkernel services (brokers, registries, FS/object services, config, tests, user-facing servers) | Freestanding Wasm MVP modules executed by WasmVM | Sandboxed service; only explicit host imports + capability handles |
| Portable applications | Wasm MVP | Sandboxed user runtime |

The native compiler no longer needs to implement general-purpose C. It needs to
compile the kernel and bootstrap/runtime code correctly and reject unsupported
constructs loudly. Services can be written in C and compiled ahead-of-time to
Wasm, without granting them native pointers, MMIO, or ambient kernel symbols.

## 2. Cardinal Kernel C (reduced native spec)

This is the language accepted by TinyCC for kernel/native C. Host Clang builds
of platform/driver modules may use the same subset plus the isolated platform
extensions below.

### 2.1 Required language subset

- Integer types: `void`, `_Bool`, `char`/`signed char`/`unsigned char`,
  `short`/`unsigned short`, `int`/`unsigned int`, `long`/`unsigned long`
  (64-bit on x86-64). `long long` is accepted only as a legacy 64-bit alias;
  new kernel code should use `long`/`uint64_t`.
- Derived types: pointers, arrays (fixed size), structs, unions, enums,
  bitfields, function pointers, `typedef`, `const`/`volatile`/`restrict`
  annotations.
- Control flow: `if`/`else`, `while`, `do`/`while`, `for`, `switch`, `break`,
  `continue`, `goto`, `return`.
- Expressions/operators: integer arithmetic, shifts, bitwise, comparisons,
  logical short-circuit, casts, `sizeof`, `_Alignof`, `_Static_assert`,
  designated initializers, string/char literals, function calls and indirect
  calls.
- Declarations/attributes: `static`, `extern` (declaration-only use),
  `inline`, `section`, `aligned`, `packed`, `weak`, `visibility`, `noreturn`,
  `must_check`, `naked`, `interrupt`, `entry`, `export`.
- Cardinal dialect extensions:
  - `__cap` opaque capability-handle type and capability conversion checks.
  - `__user`, `__kernel`, `__shared`, `__dma`, `__mmio` address-space
    annotations, `__user` dereference rejection, and
    `__builtin_addrspace_raw()`.
  - `__percore` / `__thread` / `_Thread_local` / `__seg_gs` GS-relative
    per-core storage.
  - Explicit atomics: `__atomic_load_n`, `__atomic_store_n`,
    `__atomic_exchange_n`, `__atomic_fetch_*`, `__atomic_*_fetch`,
    `__atomic_compare_exchange_n`, `__atomic_thread_fence`,
    `__atomic_signal_fence`, `__sync_*`, `__barrier()`.
  - MMIO/port/MSR/CLI/STI/HLT/PAUSE/POPCNT intrinsics.
  - `__syscall` intrinsic for user ABI code.

### 2.2 Forbidden / rejected in Kernel C

These must be hard errors in the native kernel compiler, not silently accepted
with weakened semantics:

- `_Atomic` keyword/qualifier. TinyCC rejects it with:
  `_Atomic is not supported in Cardinal Kernel C; use __atomic_* intrinsics`.
  Use explicit atomics or a spinlock instead.
- Implicit atomicity: plain loads/stores are not promoted to atomics.
- Floating point (`float`, `double`, `long double`, `_Complex`, `_Float*`).
- Variable-length arrays and alloca.
- Varargs/`__builtin_va_*` in kernel C; use fixed-argument interfaces or
  structured messages. (`common/inc/stdarg.h` remains only for host-side code
  that explicitly includes it.)
- Passing/returning structs or unions by value (use pointers).
- Computed goto, nested functions, GCC statement expressions in new code.
- Inline assembly inside TinyCC-compiled C. Architecture-specific asm stays in
  `.S` files or host-Clang-built platform modules under
  `*/platform/<arch>/`.
- Dynamic linking, libc, constructors/destructors, RTTI/exceptions, ambient
  symbol lookup across service boundaries.

### 2.3 Concurrency and memory rules

- Shared mutable state is either protected by a spinlock or accessed only via
  explicit `__atomic_*`/`__sync_*` operations with the appropriate memory order.
- No implicit atomics or compiler-invented shared-state races.
- Per-core state uses `__percore`/TLS and is accessed through GS-relative
  addressing.
- Kernel code must not dereference `__user` pointers directly; it must validate
  and copy through the user-memory helpers/capabilities.
- All modules/images are signature-verified before mapping; text is R-X and
  data/stack are NX/RW (the small boot scratch page is the documented
  exception).

### 2.4 Kernel tweaks made for this spec

- Removed every `_Atomic` qualifier from `common/`, `kernel/`, `modules/`,
  `servers/`, and `drivers/`.
- Replaced implicit `_Atomic` accesses with explicit `__atomic_*` operations
  (or plain accesses where an existing spinlock already serializes them):
  - `common/inc/stdqueue.h` + `common/src/queue.c`
  - `modules/SysMP/src/platform/x86_64/pc/mp.c`
  - `modules/SysMemory/src/allocator.c`
  - `modules/SysTaskMgr/src/task.c`
  - `modules/SysTimer/src/main.c`
  - `drivers/e1000e/src/driver.c`
  - `drivers/virtio/common/inc/virtio.h` and the virtio net/gpu/input/console
    poll-state call sites.
- TinyCC now rejects `_Atomic` at parse time so a future regression fails the
  build instead of compiling non-atomic code silently.
- Added host regression coverage for the rejection and kept the real kernel
  amalgamation compiling through TinyCC.

## 3. Wasm service model

### 3.1 Runtime contract (implemented in WasmVM)

- Freestanding `wasm32` MVP module (no WASI, no native syscalls).
- Supported values: `i32`/`i64`; linear memory is VM-owned and bounds-checked.
- Host imports are explicit and resolved by module/name against a host table
  supplied at load time. Any unresolved import, or any non-function import,
  fails module load. `wasm_load()` remains the no-import wrapper.
- Host callbacks have the shape:

```c
int host_fn(void *ctx, const uint64_t *args, uint32_t nargs, uint64_t *results);
```

  `i32` values occupy the low 32 bits of a `uint64_t` slot. Return nonzero to
  trap the guest call.
- The service-facing import namespace is `cardinal` (e.g. `cardinal.log`,
  `cardinal.ipc_call`). Capability handles cross as `i32` opaque tokens; the
  host validates them against the caller's capability table. Future imports
  that touch guest memory must receive/validate linear-memory offsets against
  `wasm_memory()` or use explicit copy helpers.
- Services do not receive MMIO/DMA/IRQ access directly. Hardware access remains
  in native drivers and is mediated through capability-bearing host imports.

### 3.2 First experiment

`servers/WasmVM/testdata/service.c` is a C service fixture compiled to wasm32
with host Clang:

```c
__attribute__((import_module("cardinal"), import_name("log")))
extern void host_log(int value);
__attribute__((import_module("cardinal"), import_name("ipc_call")))
extern int host_ipc_call(int endpoint, int op, int arg);

int service_main(int x) {
    host_log(x + 10);
    return host_ipc_call(1, 2, x * 2);
}
```

The host/in-OS tests load it with a two-entry import table, call
`service_main(5)`, verify the log argument is 15, the IPC arguments are
`(1, 2, 10)`, and the returned value is 130. They also verify that loading the
same module without a complete import table is rejected.

## 4. How code is compiled for Wasm

### 4.1 Current path: host Clang ahead-of-time

```sh
clang --target=wasm32 -nostdlib -O1 \
      -Wl,--no-entry -Wl,--export-all \
      service.c -o service.wasm
python3 tools/wasm/embed.py service.wasm wasm_service service.h
```

- Clang/LLD emits a freestanding wasm32 ELF-free module; `--no-entry` avoids
  WASI `_start`, `--export-all` exports C functions for `wasm_call()`.
- Imports are declared in C with `__attribute__((import_module(...),
  import_name(...)))`; the linker emits the wasm import section.
- `tools/wasm/embed.py` turns the `.wasm` into a C header for in-OS tests; in a
  real service loader the `.wasm` bytes are loaded from a signed container.
- This keeps the OS free of a C compiler port and is the recommended path for
  the first service migrations.

### 4.2 Self-hosting / on-device compilation options

If we want the OS to compile C services to Wasm on-device, the compiler itself
must run as a wasm (or native) module and emit wasm. Candidate approaches:

1. **TinyCC wasm32 backend (in-repo path).**
   TinyCC already has the C frontend and kernel dialect. A restricted wasm32
   backend can lower the supported integer/pointer subset to wasm (locals,
   linear-memory stack, structured control flow or PC-dispatch for unstructured
   jumps). This is the best long-term fit because it reuses the kernel C subset
   and can enforce the same restricted language rules. Prior art: Blosc/minicc
   has a restricted wasm32 backend design with PC-dispatch, and there are
   tcc-wasm builds that run TinyCC as wasm (though those do not by themselves
   add a wasm output target).
2. **c2wasm** — a self-hosting C compiler written in a curated C subset that
   compiles itself and emits WebAssembly (WAT or binary). It is a good
   reference/experiment for a small wasm compiler, but its CLI/filesystem layer
   expects a WASI-like host, so Cardinal would need a small import shim or a
   library-style integration.
3. **WCPL** — self-hosted compiler/linker/libc for a C/WASI subset, capable of
   bootstrapping itself and producing wasm. It is pre-C99 oriented (no full
   preprocessor), and also expects a WASI-ish environment; useful as a
   bootstrap experiment, less attractive as the long-term service compiler.
4. **xcc / wcc** — standalone portable-C compiler/assembler/linker/libc with a
   direct `.wasm` target (`wcc` emits wasm directly, with `--allow-undefined`
   and `--export-all` options). Written in portable C and self-hosting on
   native hosts; a plausible small on-device compiler after adapting its host
   I/O to Cardinal imports.
5. **Clang/LLVM in wasm** — exists (e.g. browser toolchains), but is tens of
   megabytes and a huge trusted surface; not appropriate inside the
   microkernel.

Near-term recommendation: keep host Clang AOT for service development and
experiments; in parallel prototype a restricted TinyCC wasm backend against the
same `cardinal` import ABI. Use c2wasm/WCPL/xcc as offline feasibility
comparisons (code size, subset coverage, import surface) before choosing an
on-device compiler.

## 5. Cardinal Lisp candidate for native services

A separate language experiment (`docs/architecture/cardinal-lisp.md`,
`tools/cardinal_lisp/`) explores a readable, statically typed s-expression
systems language as a future native service/kernel language. It includes
`f32`/`f64`, explicit modules/types, no infix syntax, and no user macros. The
Python interpreter is the semantic reference before a native compiler and
Cardinal ABI are built.

## 6. Migration path

1. **Now:** native core/drivers in reduced Cardinal Kernel C; services compiled
   by host Clang to signed wasm and run through WasmVM with explicit imports.
2. **Next:** define the small `cardinal` host-import ABI (log, IPC endpoint
   call, shared-region map/read/write, capability release) and a signed wasm
   service container/loader; move one low-risk service (e.g. config/test
   service) out of ring 0.
3. **Then:** add capability-aware Wasm host imports and service lifecycle
   (start/stop, quotas, memory limits, trap isolation); keep drivers native.
4. **Later:** on-device C -> wasm compilation experiment (TinyCC wasm backend
   or adapted small compiler), using the reduced Kernel C subset as the input
   language.
