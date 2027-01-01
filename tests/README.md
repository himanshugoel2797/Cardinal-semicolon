# Host unit tests

Small, dependency-light tests for the parts of the tree that are freestanding in
the kernel but still compile and run on the host. They need neither the cross
toolchain nor QEMU, so they are cheap to run on every change and in CI.

```bash
./scripts/run-tests.sh        # configure tests/, build, run via ctest
```

## What is covered

- **`test_checksum.c`** — the shared Internet-checksum helper
  (`servers/CoreNetwork/inc/checksum.h`) used by the IPv4/ICMP transmit paths:
  a known IPv4 header vector, the generate-then-verify round trip (and the exact
  on-wire byte orientation), carry folding, odd/empty lengths, and the
  partial-accumulate API.
- **`test_sha256.c`** — SHA-256 (`libs/crypto/sha256.c`) against FIPS 180-2
  vectors plus an incremental-vs-one-shot check. This is the hash beneath the
  module-signing MAC.
- **`test_hmac.c`** — the module-signing HMAC (`libs/crypto/hmac.c`).
  **Note:** this is a non-standard construction (see the file header and
  `notes/AUDIT.md`), so the tests pin determinism and key/message sensitivity
  rather than RFC vectors.

## Adding a test

Drop a `test_<thing>.c` in this directory that defines a `void test_<thing>(void)`
using the `CHECK` / `CHECK_EQ_U` macros from `test_framework.h`, declare it in
that header, and call it from `test_main.c`. Sources are globbed, so re-run
`run-tests.sh` (which re-configures). Keep tests free of kernel dependencies;
link real library sources via the `tests/CMakeLists.txt` rather than copying code.

- **`test_crdt.c`** — host-side CRDT v2 descriptor validator tests using a
  descriptor header generated from a Cardinal Lisp interface fixture:
  schema/interface hashes, op IDs, truncation/tampering, malformed flags/
  counts/strings/UTF-8/type references, interface lookup/compatibility.

- **`test_tinycc.c`** — host-side TinyCC compile pipeline checks: lexer/
  parser/preprocessor coverage (comments, literal/escape handling, operator
  precedence, declarations, typedefs/enums/structs/unions/bitfields, arrays,
  pointers, function pointers, control flow, sizeof/alignof, macros and
  includes), functions/ABI codegen (recursion, >6 stack args, signed/unsigned
  conversions, division/modulo, short-circuit, static locals, strings and
  initializers), microkernel dialect rules (`__cap`, `__must_check`,
  attributes and custom W^X ELF sections, address-space qualifiers/casts,
  `__percore`/TLS GS offsets, atomics/sync/fences and MMIO intrinsics),
  stack-canary setup/check/`ud2` codegen vs naked functions, error/API paths,
  ELF64 ET_EXEC structure/symbol metadata, and direct `kernel_image.c` image
  building (program/section headers, relocation patching, symbol table,
  sentinel patch and error cases). Also compiles the embedded stage-2
  selfhost source and the real kernel/common C amalgamation into an ELF with
  a compact 128 MiB `.bss` (no x86-64 execution; the in-OS SysTest suite
  covers execution, the full stage-1 -> stage-2 -> stage-3 bootstrap, and
  on-device kernel C compilation + boot-stub assembly + image linking).

- **`test_wasmvm.c`** — host-side WasmVM tests against the compiled wasm32
  fixture: arithmetic/calls, recursion, strings/memory, globals, tables/
  `call_indirect`, switch, `memory.size`/`grow`, explicit host-import
  resolution (including rejection of missing imports), and malformed input.
- **`test_forth.c`** — host-side Forth runtime tests: stack/arithmetic, colon
  definitions, recursion, `begin/until`/`while/repeat`, variables, `create`/`,`,
  output/`."`, `words`, and error handling.
