# Cardinal Lisp v0 prototype

Reference Python interpreter for the Cardinal Lisp language sketch. See
`docs/architecture/cardinal-lisp.md` for the language rules and compiler
roadmap.

```sh
python3 -m unittest discover -s tools/cardinal_lisp/tests -v
python3 tools/cardinal_lisp/interpreter.py tools/cardinal_lisp/examples/hello.cardl
```

The interpreter is a development/reference tool only; it is not part of the
OS runtime. It implements static type checking (including `f32`/`f64` floats),
structs/enums, pattern matching, explicit casts, modules/imports as metadata,
and rejects user macros.
