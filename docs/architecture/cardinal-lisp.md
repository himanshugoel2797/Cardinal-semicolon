# Cardinal Lisp — v0 language sketch

Status: prototype / language experiment. The reference implementation is
`tools/cardinal_lisp/interpreter.py` (Python 3, standard library only). It is
intended as a fast-iteration semantic reference before committing to a native
compiler and ABI.

## Goals

- Lisp's small uniform syntax and easy AST/self-hosting properties.
- Readable, maintainable code: static types, explicit modules, no hidden
  runtime behavior, no infix syntax, and no user macro culture.
- Native-systems semantics: fixed-width integers, floats, explicit casts,
  explicit memory/failure model, no GC/exceptions/ambient globals.
- Small compiler surface that can eventually be self-hosted and emit native
  x86-64 ELF/Cardinal modules directly.

## Non-goals for v0

- User-defined macros. `(macro ...)` is rejected with a type error. If macros
  are ever added, they must be hygienic, declarative, module-declared, and
  have explicit expansion diagnostics; system code should not need them.
- Infix syntax. Prefix forms only for now.
- Dynamic typing, `eval`, runtime compilation, GC, exceptions, threads.
- C headers/preprocessor/libc/Unix ABI assumptions.
- Full C compatibility. C remains a bootstrap/FFI language only.

## Surface syntax

S-expressions with `(...)` forms and `[...]` vectors used for parameter lists,
binding lists, struct fields, and enum variants. Comments are `;` line comments
and nested `#| ... |#` block comments.

```lisp
(module net.udp)

(import cardinal.ipc)
(import cardinal.region)

(export handle-packet)

(type Packet
  (struct
    [len u32]
    [data (slice u8)]))       ; slices are planned; v0 has scalar/str fields

(fn handle-packet
  "Validate and dispatch a UDP packet."
  [ctx (ptr ServiceCtx)
   pkt Packet]
  -> void
  (if (< (field pkt len) 8)
      (return)
      (ipc-send ctx pkt)))
```

The v0 interpreter implements the core without pointers/slices/capabilities
(those are the next language milestone); it does implement mutable
`bytes`/`(vec T)` collections and explicit host externs for compiler/tool
experiments:

- top-level `module`, `import`, `export` declarations (recorded as metadata),
- `type` with `(struct [field type] ...)` and
  `(enum [Variant] [Variant payload-type] ...)`,
- `fn name [param type ...] -> return-type body...`,
- `let [name expr ...] body...` (immutable sequential bindings),
- `var name type expr` and `(set! name expr)` (mutable local),
- `if`, `cond`, `match`, `do`, `while`, `break`, `continue`, `return`,
- function calls (including recursion), struct constructors, enum constructors
  `(Enum.Variant args...)`, field access `(field expr name)`,
- prefix operators: `+ - * / %`, comparisons `< <= > >= == !=`, logical
  `&& || !`, bitwise `& | ^ << >>`,
- explicit casts `(as expr type)`,
- mutable `bytes` buffers and generic `(vec T)` vectors:
  - `bytes-new`, `bytes-from-str`, `bytes-to-str`, `bytes-len`,
    `bytes-get`, `bytes-set!`, `bytes-push!`
  - `vec-new`, `vec-push!`, `vec-len`, `vec-get`, `vec-set!`
  - `str-get`
- host imports: `(extern "cardinal" name [params] -> ret)` declarations bound to
  host callbacks by the embedding interpreter;
- mutable struct fields: `(set-field! target field value)`, where `target` is
  a mutable variable or a field path rooted at one (`var` local or
  `(mut name type)` parameter).
- explicit mutable parameters: `(fn f [p Point (mut c Cursor)] -> ...)`;
  mutable parameters are passed by reference to a caller lvalue, while normal
  parameters are immutable value bindings.
- builtins: `println`, `len`, `str-byte-len`, `str-concat`, `int->str`,
  `float->str`, `panic`, `f32-bits`/`bits-f32`, `f64-bits`/`bits-f64`.

### Types

Primitive types:

- `void`, `bool`
- signed integers: `i8`, `i16`, `i32`, `i64`
- unsigned integers: `u8`, `u16`, `u32`, `u64`, `usize`
- floats: `f32`, `f64`
- `bytes` (mutable byte buffer)
- `cap` (opaque capability handle; wire/native size 8; explicit u64<->cap casts,
  equality, recursive capability validation in IPC stubs)
- `str` (v0; immutable string value)
- `(vec T)` (mutable generic vector)

User types: named structs and enums. Type checking is static and explicit:

- integer/float literals adopt an expected type when one is known; otherwise
  integer literals default to `i64` and float literals to `f64`;
- no implicit integer-width or int<->float conversion; use `(as expr type)`;
- arithmetic/comparison requires matching operand types (literals may adopt
  the other operand's type);
- integers wrap at their declared width; division/modulo by zero traps;
- floats follow IEEE `f64`, with `f32` rounded to single precision; float
  division by zero traps in the reference interpreter (native backend may
  choose IEEE inf/NaN explicitly if desired);
- `if`/`cond`/`match` branches must have the same type;
- functions check argument count/types and return type;
- structs and enums are value types: reads, `let`/`var` bindings, `set!`,
  function arguments/returns, field access, and `(vec T)` elements copy
  value-type structs/enums recursively. `bytes` and `(vec T)` are mutable
  reference collections; copying a struct shares those collections;
- `set-field!` mutates only an explicit mutable lvalue: a `var` local, a
  `(mut name type)` parameter, or a field path rooted at one. Immutable `let`
  bindings and ordinary parameters are rejected at type-check time;
- a `(mut name type)` parameter requires a mutable lvalue argument at the call
  site; `set!` inside the callee rebinds that caller lvalue. Passing a value
  expression or immutable binding to a mutable parameter is a type error.

### Macro discipline

There are no user macros in v0. Core forms (`let`, `cond`, `match`, `while`,
etc.) are compiler-provided and fixed. This deliberately trades Lisp's
unbounded metaprogramming for readability and a small trusted compiler. If
later needed, macros should be a separate, explicit feature with expansion
traces and module-level declarations, not an ambient default.

## Reference implementation

```sh
python3 -m unittest discover -s tools/cardinal_lisp/tests -v
python3 tools/cardinal_lisp/interpreter.py tools/cardinal_lisp/examples/hello.cardl
python3 tools/cardinal_lisp/interpreter.py tools/cardinal_lisp/examples/hello.cardl --check
```

The interpreter parses, statically type-checks, then evaluates. It is only a
development/reference tool; it is not part of the OS or trusted runtime.

## Reflection and IPC interfaces

Cardinal Lisp has two deliberate reflection layers; neither requires runtime
`eval` or dynamic code generation.

### Compile-time reflection

The type checker records full type metadata in `CheckedProgram`:

- `type_names`, `structs` (fields + computed layouts), `enums` (variants +
  payloads), `functions`, `externs`, `interfaces`, `imports`, `exports`.
- `Program.describe()` returns JSON-serializable metadata: type IDs/names,
  sizes/alignments, struct field offsets, enum variants, interface operations,
  function signatures, and module imports/exports.
- CLI: `python3 tools/cardinal_lisp/interpreter.py file.cardl --describe`.

This metadata is intended for tooling, IDL/stub generation, schema validation,
and the eventual compiler; it is available at compile time without any runtime
reflection cost.

### Interface declarations

Interfaces are first-class declarations for IPC-style service contracts:

```lisp
(interface Storage
  (op read [offset u64 length u32] -> u32)
  (op reset [] -> void)
  (oneway notify [event u32 status Status]))
```

- `op` has typed parameters and a return type.
- `oneway` has typed parameters and an implicit `void` return.
- The type checker validates parameter/return types, duplicate interface/op
  names, and duplicate parameter names.
- Interfaces are recorded in compile-time metadata; generated stub/codegen
  integration is the next layer on top of this metadata.

### Optional runtime type descriptors

A module opts in with a top-level `(reflect)` declaration. Only then does the
compiler emit a bounded, pointer-free descriptor blob:

- Compiler: emits `.section .cardinal_types,"a",@progbits` with symbols
  `cardinal_types` and `cardinal_types_len`.
- Interpreter: `Program.descriptor_bytes()` returns the same canonical bytes
  (or `None` when `(reflect)` is absent); CLI:
  `--descriptor-out file.bin`.
- Format (`tools/cardinal_lisp/descriptors.py`): magic `CRDT`, version 2,
  flags, overall 64-bit schema hash, counts, length-prefixed UTF-8 strings,
  type descriptors (primitive/struct/enum/vec, size/align/fields/offsets/
  variants), interface descriptors (name, interface schema hash, ops/params/
  return types/oneway flag), function signatures (extern flag + module), and
  optional module/imports/exports metadata (flags bit1, appended after
  functions).
- `describe_program()` returns `schema_hash` and per-interface `schema_hash`;
  the overall schema hash is FNV-1a64 over the canonical encoded payload and
  each interface hash covers the encoded type section + interface name +
  operations (so referenced type layout/variant changes invalidate it).
  `schema_compatible()`, `interface_schema_hash_from_desc()` and
  `interface_compatible()` provide compatibility checks.
- `decode_descriptors(data)` validates magic/version/counts/string bounds/type
  references/trailing bytes/schema hash/interface hashes and returns structured
  metadata.
- C bridge: `tools/cardinal_lisp/c_bridge.py` emits a C header with schema and
  interface hash/op constants plus the descriptor array in `.cardinal_types`
  (so host-Clang-built CELF modules carry the same metadata as TinyCC images).
  By default the header embeds a `static const` array for single-TU use; pass
  `--source out.c` to generate a declarations-only header plus one `.c`
  definition so multiple TUs can include the header without duplicate blobs.
  The C-side validator lives in `modules/inc/SysIPC/crdt.h` and
  `modules/SysIPC/src/crdt.c` (`crdt_validate`, `crdt_find_interface`,
  `crdt_interface_compatible`), compiled into SysIPC and covered by host and
  in-OS tests.

The descriptor table is intended for service registration, interface
introspection, generic IPC validation, and compatibility hashes. It is
optional, read-only, and contains no code pointers or arbitrary addresses.
Recursive by-value types are rejected by descriptor layout calculation (the
loader/compiler can diagnose this cleanly).

### Typed IPC stub generation and wire validation

`tools/cardinal_lisp/ipcgen.py` consumes checked interface metadata and
generates Cardinal Lisp source to append to the module:

```sh
python3 tools/cardinal_lisp/ipcgen.py file.cardl -o stubs.cardl
```

Generated pieces per interface `Iface` and operation `op`:

- client stub `(Iface-op endpoint-cap params...) -> ret`:
  - validates the endpoint capability and every capability field recursively
  - encodes request fields into a bounded `bytes` buffer
  - calls host transport `ipc-call` (or `ipc-call-oneway`)
  - validates exact reply length, decodes the reply, and validates any
    returned capabilities
- generated wire cursors are passed to decode helpers as explicit
  `(mut c CardinalWireCursor)` parameters and stored in mutable local `var`
  bindings, matching the language's value/mutable-reference rules;
- server handler `(Iface-op-server req-bytes) -> reply-bytes`:
  - checks exact request length
  - decodes/validates request params (including recursive caps)
  - calls user implementation `(Iface-op-impl params...)`
  - validates/encodes the reply
- dispatcher `(Iface-dispatch op req-bytes) -> reply-bytes` with unknown-op trap
- wire codecs for fixed-size types: little-endian integers, `f32`/`f64` IEEE
  bits, bool as 0/1 byte, `cap` as u64, structs sequential with no padding,
  fixed-payload enums as u32 tag + zero-padded fixed payload area, and
  dynamic-payload enums as u32 tag + unpadded variant-specific payload
- host transport imports expected:
  - `ipc-call [endpoint cap op u32 req bytes] -> bytes`
  - `ipc-call-oneway [endpoint cap op u32 req bytes] -> void`
  - `ipc-cap-valid [c cap] -> bool`

Wire codecs now support fixed-size primitives/structs/enums plus dynamic
`bytes`, `str`, and `(vec T)` (u32 length/count followed by data/elements;
UTF-8 for strings). All messages are checked against a configurable `max_wire`
bound; fixed messages also get exact length checks; dynamic messages get
cursor-end/trailing-byte and truncation checks. Before allocating or encoding
dynamic requests/replies, generated stubs compute the encoded size with
checked `u64` arithmetic (`cardinal-wire-size-*` helpers, `str-byte-len`) and
trap if it exceeds `max_wire`; the post-encode `cardinal-wire-require-max`
check remains as defense in depth. Zero-size vector elements are
rejected (avoiding count-only unbounded decode loops), fixed-enum padding
bytes must be zero, and length/count encoders trap on >u32 values. Dynamic
enum payloads (`bytes`, `str`, `(vec T)`, dynamic structs) are supported via
the tag + unpadded variant payload layout; fixed-payload enums keep the padded
layout. Generated internal names use a reserved
`cardinal-wire-` prefix and local names are chosen to avoid parameter
collisions; generated function/interface name collisions fail generation with
a clear error. Generated stubs target the interpreter/type-checker; the
native compiler will need struct/enum/match/bytes/vec codegen before it can
compile them directly.

## Stage-1 compiler spike

`tools/cardinal_lisp/compiler.py` compiles the typed AST to AT&T-syntax
x86-64 assembly for the integer/bool core:

- functions, calls, recursion, parameters (up to 6 integer / 8 float), return
  values
- `let`, `var`/`set!`, `if`, `cond`, `do`, `while`, `break`, `continue`,
  `return`, scalar `match` (integer/bool literals, wildcard, binding)
- fixed-width integer arithmetic/comparisons/bitwise/casts, bool logic
- `f32`/`f64` literals, arithmetic, comparisons (including ordered/NaN-aware
  equality/inequality), int<->float and f32<->f64 casts, mixed integer/SSE
  parameters and calls
- `cap` as an opaque 64-bit scalar (casts to/from `u64`, equality, calls)
- scalar `match` on integer/bool values (literal, wildcard, binding patterns)
- extern calls (emitted as external assembly symbols)

It intentionally rejects structs/enums (including enum/string/float match
patterns), strings, collections, float modulo, and builtins for now; those are
the next backend milestones. The
emitted assembly uses a simple SysV-compatible register convention
(rdi/rsi/rdx/rcx/r8/r9 and xmm0..xmm7 args, rax/xmm0 results) so it can be
assembled with a cross assembler for structural tests. The final Cardinal ABI
and direct ELF/CELF writer will replace this assembly-output spike; it does
not introduce a C/Linux runtime dependency.

The spike was also validated end-to-end by linking generated integer-core and
float modules with tiny `_start` harnesses and executing them on an x86-64 host
(exit status 0), in addition to the assembly-only tests in the Python suite.

## Is a self-hosting compiler feasible?

Yes. The language is intentionally much smaller than C:

- s-expression reader/parser: a few hundred lines;
- explicit-type checker with local inference: ~1–2k lines;
- direct x86-64 backend (or a small IR/assembler + ELF/CELF writer): ~3–6k
  lines, borrowing ideas/code structure from the in-repo TinyCC backend,
  `mini_asm.c`, and `kernel_image.c`;
- no preprocessor, macros, C headers, libc, or Unix ABI compatibility.

A practical bootstrap path:

1. **Stage 0 — Python reference (current):** lock down syntax, type rules, and
   semantics with tests; mutable `bytes`/`(vec T)` collections and host externs
   are already available for compiler/tool experiments.
2. **Stage 1 — Python compiler -> native x86-64 ELF/CELF (in progress):** the
   integer/bool and float core now emits x86-64 assembly and assembles cleanly;
   next add structs/enums/match, collections, and direct ELF/CELF emission for
   a Cardinal ABI.
3. **Grow the language for compiler-writing:** arrays/slices, pointers/regions/
   capability types, explicit allocator/region APIs, maybe maps/hash tables in
   a small standard module.
4. **Stage 2 — compiler written in Cardinal Lisp:** run it on the Python
   interpreter to compile itself to native x86-64. This proves self-hosting
   before needing an on-device compiler.
5. **Stage 3 — self-hosted compiler:** compile the compiler with itself,
   verify a fixed point, and define the Cardinal ABI/CELF module format.
   TinyCC/C remains only stage-0/bootstrap and low-level driver bring-up.

The hard parts are not the parser or type checker; they are the native backend
and runtime/memory model (buffers, strings, allocators, host I/O). Those should
be designed as explicit language/library features, not hidden C/libc
assumptions.

## Known prototype limitations

These are intentionally documented rather than hidden; they are not all equal
in priority:

- **Descriptor binary module/imports/exports metadata** is appended after the
  function table when present (header flags bit1), so older blobs without the
  flag remain readable; type IDs are FNV-1a32 with collision detection, not a
  cryptographic hash.
- **Native compiler backend is still partial:** structs/enums/match, strings,
  bytes/vec, cap, and mutable parameters/`set-field!` codegen are not yet
  implemented there, so generated IPC stubs currently run under the
  interpreter/type-checker.
- **Descriptor function metadata does not encode parameter mutability**
  (interface/extern parameters are immutable by value); mutability is a
  call-site binding property, not part of the IPC wire schema.
- The C descriptor validator uses a sorted type-ID table/binary search; other
  descriptor validation remains intentionally simple and bounded.
