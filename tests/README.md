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

- **`test_tinycc.c`** — host-side TinyCC compile pipeline checks: ELF64
  ET_EXEC headers/section counts, symbol lookup, includes/macros/structs/
  bitfields/designated initializers, error paths, microkernel dialect rules
  (`__cap`/`__must_check`), attributes and custom ELF sections, address-space
  qualifiers, per-core/TLS metadata, atomic/MMIO intrinsic compilation,
  compiling the embedded stage-2 selfhost source, and compiling the real
  kernel/common C amalgamation into an ELF with a compact 128 MiB `.bss` (no
  x86-64 execution; the in-OS SysTest suite covers execution, the full
  stage-1 -> stage-2 -> stage-3 bootstrap, and on-device kernel C compilation
  + boot-stub assembly + image linking).

- **`test_wasmvm.c`** — host-side WasmVM tests against the compiled wasm32
  fixture: arithmetic/calls, recursion, strings/memory, globals, tables/
  `call_indirect`, switch, `memory.size`/`grow`, and malformed input.
- **`test_forth.c`** — host-side Forth runtime tests: stack/arithmetic, colon
  definitions, recursion, `begin/until`/`while/repeat`, variables, `create`/`,`,
  output/`."`, `words`, and error handling.
