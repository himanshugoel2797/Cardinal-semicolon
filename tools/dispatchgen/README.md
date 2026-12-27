# dispatchgen

Host-side C code generator for Cardinal microkernel IPC interfaces.

`dispatchgen.py` reads a small, strict interface definition language (IDL)
file and emits a C header and source file containing:

- request/reply structs for every operation,
- opcode macros (`1..N`, in declaration order),
- a dispatch-table type entry list (`ipc_dispatch_entry_t`) with
  size-checking wrappers around the server handlers,
- client stub functions that forward to `ipc_call()`.

The generator uses only the Python 3 standard library and produces
deterministic output (no timestamps, no machine-specific paths).

## Usage

```sh
tools/dispatchgen/dispatchgen.py <input.iface> --header <out.h> --source <out.c>
```

Example:

```sh
tools/dispatchgen/dispatchgen.py interfaces/blk.iface \
    --header generated/blk.h --source generated/blk.c
```

The generated source includes the header by basename (`#include "blk.h"`), so
the two output files are expected to live in the same directory (or the
header's directory must be on the include path).

On malformed input the tool prints a diagnostic with a line number to stderr,
exits non-zero, and writes no output files.

## IDL format

The grammar is intentionally small and strict:

```text
file      := interface EOF
interface := 'interface' IDENT 'version' NUMBER '{' op+ '}'
op        := 'op' IDENT '(' field_list? ')' ';'
field     := direction (type IDENT | 'bytes' IDENT '[' NUMBER ']')
field_list:= field (',' field)*
direction := 'in' | 'out'
type      := 'u8' | 'u16' | 'u32' | 'u64' | 'i8' | 'i16' | 'i32' | 'i64' | 'bool'
```

- `#` starts a comment that runs to the end of the line. Blank lines are
  ignored.
- Exactly one `interface` block per file, with a positive `version` (`>= 1`,
  at most `0xFFFFFFFF`).
- At least one operation is required.
- Operation names must be unique (case-insensitively, because generated C
  symbols lowercase them).
- Field names must be unique within an operation, across both `in` and `out`.
- `bytes` fields must have an explicit array length of at least `1`.
- Names must be valid C identifiers and must not be C keywords.
- An operation may have no fields (`op ping();`).
- Whitespace (including newlines) is free-form between tokens.

### Example

```text
# Block device service
interface blk version 2 {
    # Read a block and report status.
    op read(in u64 lba, in bytes buf[512], out bytes data[512], out i32 status);
    op ping();
}
```

### Type mapping

| IDL type | C type          |
|----------|-----------------|
| `u8`     | `uint8_t`       |
| `u16`    | `uint16_t`      |
| `u32`    | `uint32_t`      |
| `u64`    | `uint64_t`      |
| `i8`     | `int8_t`        |
| `i16`    | `int16_t`       |
| `i32`    | `int32_t`       |
| `i64`     | `int64_t`       |
| `bool`   | `bool`          |
| `bytes name[N]` | `uint8_t name[N]` |

`in` fields become fields of the `_req_t` struct; `out` fields become fields
of the `_rep_t` struct, both in declaration order. If an operation has no `in`
fields (or no `out` fields), the corresponding struct contains a single
`uint8_t reserved;` member so the C struct is never empty.

## Generated API

All generated symbols use `<lower>` = interface name lowercased and
`<UPPER>` = interface name uppercased. Operation names are lowercased for
functions/structs and uppercased for macros.

### Header (`--header`)

- Include guard `CARDINAL_<UPPER>_DISPATCH_H`.
- Includes `<stdint.h>`, `<stdbool.h>`, `<stddef.h>`, `<cardinal/cs_error.h>`
  and `"SysIPC/ipc.h"`.
- Interface metadata and opcodes:

  ```c
  #define BLK_VERSION 2
  #define BLK_OP_READ 1
  #define BLK_OP_PING 2
  #define BLK_DISPATCH_COUNT 2
  ```

- Per-operation structs:

  ```c
  typedef struct blk_read_req_t {
      uint64_t lba;
      uint8_t buf[512];
  } blk_read_req_t;

  typedef struct blk_read_rep_t {
      uint8_t data[512];
      int32_t status;
  } blk_read_rep_t;
  ```

- Server handler declaration (the service must implement this function):

  ```c
  cs_error blk_handle_read(void *ctx, const blk_read_req_t *req, blk_read_rep_t *rep);
  ```

- Handler function-pointer typedef:

  ```c
  typedef cs_error (*blk_read_handler_t)(void *ctx, const blk_read_req_t *req, blk_read_rep_t *rep);
  ```

- Client stub declaration:

  ```c
  cs_error blk_read(ipc_cap_t cap, const blk_read_req_t *req, blk_read_rep_t *rep);
  ```

- Dispatch table declaration:

  ```c
  extern const ipc_dispatch_entry_t blk_dispatch[];
  ```

### Source (`--source`)

- Client stub: returns `CS_INVALIDARG` if `req` or `rep` is `NULL`,
  otherwise calls
  `ipc_call(cap, <OPCODE>, req, sizeof(*req), rep, sizeof(*rep))`.
- Static dispatch wrapper `<lower>_wrap_<op>`: rejects `NULL` pointers and
  requests/replies whose lengths do not exactly match `sizeof(<req_t>)` /
  `sizeof(<rep_t>)` with `CS_INVALIDARG`, then forwards to
  `<lower>_handle_<op>(ctx, ...)`.
- Dispatch table `<lower>_dispatch[]` with one entry per operation in opcode
  order:

  ```c
  const ipc_dispatch_entry_t blk_dispatch[] = {
      {
          .op = BLK_OP_READ,
          .req_size = (uint32_t)sizeof(blk_read_req_t),
          .rep_size = (uint32_t)sizeof(blk_read_rep_t),
          .handler = blk_wrap_read,
      },
      ...
  };
  ```

### Assumed IPC definitions

`"SysIPC/ipc.h"` is assumed to provide:

```c
typedef uint64_t ipc_cap_t;

typedef cs_error (*ipc_handler_fn)(void *ctx, const void *req, uint32_t req_len,
                                   void *rep, uint32_t rep_len);

typedef struct {
    uint32_t op;
    uint32_t req_size;
    uint32_t rep_size;
    ipc_handler_fn handler;
} ipc_dispatch_entry_t;

cs_error ipc_call(ipc_cap_t cap, uint32_t op, const void *req, uint32_t req_len,
                  void *rep, uint32_t rep_len);
```

## Tests

```sh
# directly
python3 tools/dispatchgen/tests/test_dispatchgen.py

# or via unittest discovery
python3 -m unittest discover -s tools/dispatchgen/tests
```

The suite covers parsing, validation failures, generated header/source
content, determinism, and CLI behavior. If `gcc` is available, it also
compiles and runs the generated code against minimal stub headers to verify
the wrappers, dispatch table and client stubs at runtime; otherwise that test
is skipped.
