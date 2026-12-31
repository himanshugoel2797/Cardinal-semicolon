// Copyright (c) 2026 Himanshu Goel
// MIT License
//
// Shared contract between the in-OS selfhost bootstrap test and the stage-2 /
// stage-3 TinyCC programs it loads as ring-3 user tasks.
#ifndef CARDINAL_TINYCC_SELFHOST_H
#define CARDINAL_TINYCC_SELFHOST_H

#define TINYCC_SH_HEAP_BASE 0x10000000UL
#define TINYCC_SH_HEAP_SIZE (32UL * 1024 * 1024)
#define TINYCC_SH_RESULT_ADDR 0x2000000UL
#define TINYCC_SH_ELF_ADDR 0x3000000UL
#define TINYCC_SH_MAX_ELF (4UL * 1024 * 1024)

#define TINYCC_SH_MAGIC_STAGE2 0x53484f53UL /* 'SHOS' */
#define TINYCC_SH_MAGIC_PROBE 0x50524f42UL  /* 'PROB' */

typedef struct {
    unsigned long magic;
    unsigned long rc;
    unsigned long elf_len;
    unsigned long text_len;
    unsigned long data_len;
    unsigned long entry;
    unsigned long main_addr;
    unsigned long heap_peak;
    unsigned long err_line;
    unsigned long attr_ok;
    char err[160];
} tinycc_selfhost_result_t;

#endif
