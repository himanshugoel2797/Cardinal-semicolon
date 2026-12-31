# Cardinal Lisp v0 prototype

Reference Python interpreter for the Cardinal Lisp language sketch. See
`docs/architecture/cardinal-lisp.md` for the language rules and compiler
roadmap.

```sh
python3 -m unittest discover -s tools/cardinal_lisp/tests -v
python3 tools/cardinal_lisp/interpreter.py tools/cardinal_lisp/examples/hello.cardl
python3 tools/cardinal_lisp/compiler.py tools/cardinal_lisp/examples/compiled.cardl -o /tmp/compiled.s
```

The interpreter is a development/reference tool only; it is not part of the
OS runtime. It implements static type checking (including `f32`/`f64` floats),
structs/enums, pattern matching, explicit casts, modules/imports as metadata,
mutable `bytes`/`(vec T)` collections, host externs, and rejects user macros.

`compiler.py` is an early stage-1 backend spike: it emits AT&T x86-64 assembly
for the integer/bool and `f32`/`f64` core (functions, calls, recursion, control
flow, arithmetic, comparisons, bitwise, casts, break/continue, extern calls,
SSE float args/returns). Structs/enums/match, collections, float modulo, and
direct ELF/CELF output are next.
