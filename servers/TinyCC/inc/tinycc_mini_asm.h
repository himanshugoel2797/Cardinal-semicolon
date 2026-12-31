// Copyright (c) 2026 Himanshu Goel
// MIT License
//
// Tiny focused assembler for the kernel boot/trampoline stubs. It implements
// only the GAS-syntax subset used by boot.S and trampoline.S, enough to replace
// the host assembler dependency without pulling in a general x86 assembler.
#ifndef CARDINAL_TINYCC_MINI_ASM_H
#define CARDINAL_TINYCC_MINI_ASM_H

#include "tinycc.h"

typedef struct {
    char name[64];
    int target;      // 0 = boot blob, 1 = trampoline blob
    size_t offset;   // offset inside target blob
} tinycc_asm_reloc_t;

typedef struct {
    uint8_t *boot;       // assembled .bootstrap_code blob (base 0x100000)
    size_t boot_len;
    uint64_t entry;      // address of _start
    uint8_t *tramp;      // .trampoline_code + .multiboot + .trampoline_data
    size_t tramp_len;
    size_t trampoline_code_len;
    size_t multiboot_off;
    size_t multiboot_len;
    size_t trampoline_data_off;
    size_t trampoline_data_len;
    tinycc_asm_reloc_t *relocs;
    int nrelocs;
    char err[128];
    int err_line;
} tinycc_asm_result_t;

// Assemble boot_src and tramp_src together (cross-file labels like _start in
// the multiboot header resolve). Returns 0 on success.
int tinycc_assemble_boot(const char *boot_src, const char *tramp_src,
                         tinycc_asm_result_t *out);

void tinycc_asm_result_free(tinycc_asm_result_t *res);

#endif
