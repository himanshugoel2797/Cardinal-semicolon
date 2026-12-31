// Copyright (c) 2026 Himanshu Goel
// MIT License
//
// Tiny on-device/host image linker for a TinyCC-compiled kernel C image. It
// combines the compiled C text/data/bss with the prebuilt boot/trampoline
// assembly blobs, patches the few absolute addresses the boot assembly needs,
// and emits an ELF64 image with loadable program headers for GRUB.
#ifndef CARDINAL_TINYCC_KERNEL_IMAGE_H
#define CARDINAL_TINYCC_KERNEL_IMAGE_H

#include "tinycc.h"
#include "tinycc_mini_asm.h"

typedef struct {
    uint64_t entry;
    uint64_t kernel_end_phys;
    uint64_t main_addr;
    uint64_t tramp_stack_addr;
    uint64_t smp_bootstrap_addr;
    uint64_t text_addr;
    uint64_t text_len;
    uint64_t data_addr;
    uint64_t data_len;
    uint64_t bss_addr;
    uint64_t bss_len;
    uint64_t percore_len;
} tinycc_kernel_image_info_t;

// Build a bootable ELF image from a compiled kernel C result and the assembled
// boot/trampoline stubs. *out is malloc'd and must be freed by the caller.
int tinycc_kernel_image_build(const tinycc_result_t *res,
                              const tinycc_asm_result_t *asmres,
                              uint8_t **out, size_t *out_len,
                              tinycc_kernel_image_info_t *info);

#endif
