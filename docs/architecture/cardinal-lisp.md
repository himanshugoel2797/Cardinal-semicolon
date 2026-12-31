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
(those are the next language milestone); it does implement:

- top-level `module`, `import`, `export` declarations (recorded as metadata),
- `type` with `(struct [field type] ...)` and
  `(enum [Variant] [Variant payload-type] ...)`,
- `fn name [param type ...] -> return-type body...`,
- `let [name expr ...] body...` (immutable sequential bindings),
- `var name type expr` and `(set! name expr)` (mutable local),
- `if`, `cond`, `match`, `do`, `while`, `return`,
- function calls (including recursion), struct constructors, enum constructors
  `(Enum.Variant args...)`, field access `(field expr name)`,
- prefix operators: `+ - * / %`, comparisons `< <= > >= == !=`, logical
  `&& || !`, bitwise `& | ^ << >>`,
- explicit casts `(as expr type)`,
- builtins: `println`, `len`, `str-concat`, `int->str`, `float->str`.

### Types

Primitive types:

- `void`, `bool`
- signed integers: `i8`, `i16`, `i32`, `i64`
- unsigned integers: `u8`, `u16`, `u32`, `u64`, `usize`
- floats: `f32`, `f64`
- `str` (v0; immutable string value)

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
- functions check argument count/types and return type.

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
   semantics with tests.
2. **Stage 1 — Python compiler -> native x86-64 ELF/CELF:** compile a useful
   subset (integers, floats, functions, structs/enums, match, simple control
   flow) directly to native code; run under a small test harness/Cardinal
   user task.
3. **Grow the language for compiler-writing:** mutable byte buffers/strings,
   arrays/slices, pointers/regions/capability types, explicit allocator/host
   imports, maybe maps/hash tables in a small standard module.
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
