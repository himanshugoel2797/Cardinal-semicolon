// Copyright (c) 2026 Himanshu Goel
// MIT License
#ifndef CARDINAL_TINYCC_H
#define CARDINAL_TINYCC_H

#include "tinycc_rt.h"

// TinyCC -- an in-OS, freestanding compiler for a practical subset of C that
// emits native x86-64 ELF ET_EXEC images directly (no assembler or linker).
// It is deliberately tiny compared to porting GCC/Clang and demonstrates an
// incremental self-hosting path: the compiler is cross-built once on the host,
// then runs on-device to build user programs and bootstrap later stages of
// itself (see servers/TinyCC/selfhost and docs/architecture/self-hosting-approaches.md).

// Symbol flags recorded from TinyCC's kernel/module attributes.
#define TINYCC_SYM_WEAK       0x01
#define TINYCC_SYM_MUST_CHECK 0x02
#define TINYCC_SYM_NAKED      0x04
#define TINYCC_SYM_INTERRUPT  0x08
#define TINYCC_SYM_EXPORT     0x10
#define TINYCC_SYM_ENTRY      0x20
#define TINYCC_SYM_PERCORE    0x40

typedef struct {
    uint64_t addr;
    uint64_t size;
    int kind; // 1 = function, 2 = global object
    int binding; // 0 = global, 1 = weak
    int visibility; // 0 default, 1 internal, 2 hidden, 3 protected
    int flags; // TINYCC_SYM_* bits
    char section[32];
    char export_name[32];
} tinycc_symbol_t;

typedef struct {
    uint8_t *elf;        // full ELF image (malloc'd)
    size_t elf_len;
    uint64_t entry;      // ELF entry virtual address
    uint64_t text_addr;  // virtual address of .text
    uint64_t data_addr;  // virtual address of .data
    size_t text_len;
    size_t data_len;
    uint64_t bss_addr;   // virtual address of .bss
    size_t bss_len;
    size_t percore_len;  // bytes reserved by __percore/__thread globals
    uint8_t *text;       // raw .text bytes (malloc'd; alias into elf okay? copied)
    uint8_t *data;       // raw .data bytes (malloc'd)
    char **sym_names;    // symbol names (malloc'd copies)
    tinycc_symbol_t *syms;
    size_t nsyms;
    char err[160];
    int line;
} tinycc_result_t;

// Compile src (NUL-terminated) into an ELF user image based at 0x400000.
int tinycc_compile(const char *src, tinycc_result_t *out);

// Compile with an explicit .text base virtual address (used by in-kernel
// execution tests that map the image at a kernel vmalloc address).
int tinycc_compile_at(const char *src, uint64_t text_base, tinycc_result_t *out);

// Optional #include resolver. The callback returns the included file contents
// (NUL-terminated or with *len set) valid for the duration of the compile, or
// NULL if the file is not found. is_angle is 1 for <...> and 0 for "...".
typedef const char *(*tinycc_include_fn)(void *ctx, const char *name,
                                         int is_angle, size_t *len);

// Compile with an include resolver (used for multi-header on-device programs).
int tinycc_compile_ex(const char *src, uint64_t text_base,
                      tinycc_include_fn include_fn, void *include_ctx,
                      tinycc_result_t *out);

void tinycc_result_free(tinycc_result_t *res);

// Resolve a function/global symbol by name from a compile result.
int tinycc_find_symbol(const tinycc_result_t *res, const char *name,
                       uint64_t *addr, uint64_t *size, int *kind);

#endif
