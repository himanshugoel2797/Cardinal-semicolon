# Cardinal Lisp v0 prototype

Reference Python interpreter for the Cardinal Lisp language sketch. See
`docs/architecture/cardinal-lisp.md` for the language rules and compiler
roadmap.

```sh
python3 -m unittest discover -s tools/cardinal_lisp/tests -v
python3 tools/cardinal_lisp/interpreter.py tools/cardinal_lisp/examples/hello.cardl
python3 tools/cardinal_lisp/compiler.py tools/cardinal_lisp/examples/compiled.cardl -o /tmp/compiled.s
python3 tools/cardinal_lisp/interpreter.py tools/cardinal_lisp/examples/hello.cardl --describe
python3 tools/cardinal_lisp/ipcgen.py tools/cardinal_lisp/examples/service.cardl -o /tmp/stubs.cardl
```

The interpreter is a development/reference tool only; it is not part of the
OS runtime. It implements static type checking (including `f32`/`f64` floats),
structs/enums, pattern matching, explicit casts, modules/imports as metadata,
mutable `bytes`/`(vec T)` collections, host externs, and rejects user macros.

`descriptors.py` implements compile-time reflection (`describe_program`) and
the optional `CRDT` v1 runtime type/interface descriptor format
(`encode_descriptors`/`decode_descriptors`). Modules opt in with `(reflect)`;
interfaces are declared with `(interface Name (op ...) (oneway ...))` and the
compiler emits `.cardinal_types` metadata when requested.

`ipcgen.py` generates typed IPC client/server stubs, dispatchers, wire codecs
for primitives/structs/enums plus dynamic `bytes`/`str`/`(vec T)`, exact-size
or max-wire/cursor-end validation, and recursive capability validation from
`interface` metadata. `descriptors.py` emits CRDT v2 blobs with schema and
interface hashes; `c_bridge.py` emits a C header embedding the same descriptor
blob in `.cardinal_types` for CELF/SysIPC integration (`modules/SysIPC/src/crdt.c`
validates it on the C side).

`compiler.py` is an early stage-1 backend spike: it emits AT&T x86-64 assembly
for the integer/bool and `f32`/`f64` core (functions, calls, recursion, control
flow, arithmetic, comparisons, bitwise, casts, break/continue, extern calls,
SSE float args/returns). Structs/enums/match, collections, float modulo, and
direct ELF/CELF output are next.
