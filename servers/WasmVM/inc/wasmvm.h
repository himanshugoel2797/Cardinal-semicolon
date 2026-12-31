// Copyright (c) 2026 Himanshu Goel
// MIT License
#ifndef CARDINAL_WASMVM_H
#define CARDINAL_WASMVM_H

#include <stddef.h>
#include <stdint.h>

// WasmVM -- a compact in-OS interpreter for a practical WebAssembly MVP subset.
// This is the "portable bytecode" self-hosting path: the host's existing
// Clang compiles C to wasm32 (no OS-side compiler port), and the OS only ships
// this small interpreter. Values are i32/i64 (stored in uint64_t slots).

typedef struct wasm_module wasm_module_t;

// Host function imported by a wasm module. args[]/results[] are i32/i64
// values stored in uint64_t slots (i32 values are in the low 32 bits).
// Return 0 on success; nonzero traps the guest call.
typedef int (*wasm_host_fn)(void *ctx, const uint64_t *args, uint32_t nargs,
                            uint64_t *results);

typedef struct {
    const char *module; // import module name, e.g. "cardinal"
    const char *name;   // import field name, e.g. "ipc_call"
    wasm_host_fn fn;
    void *ctx;
} wasm_host_import_t;

// Load a freestanding wasm module with no imports (convenience wrapper).
int wasm_load(const uint8_t *bytes, size_t len, wasm_module_t **out);

// Load a module and resolve its function imports against the supplied table.
// Every import must resolve; unresolved or non-function imports fail cleanly.
int wasm_load_ex(const uint8_t *bytes, size_t len,
                 const wasm_host_import_t *imports, uint32_t nimports,
                 wasm_module_t **out);

int wasm_call(wasm_module_t *m, const char *export_name,
              const uint64_t *args, int nargs, uint64_t *result);
int wasm_memory(wasm_module_t *m, uint8_t **data, size_t *len);
void wasm_free(wasm_module_t *m);

#endif
