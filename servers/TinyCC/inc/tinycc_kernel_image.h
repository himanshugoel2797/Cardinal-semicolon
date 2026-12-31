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
} tinycc_kernel_image_info_t;

// Build a bootable ELF image from a compiled kernel C result and raw
// .multiboot / .trampoline_code section blobs extracted from the boot-linked
// kernel. *out is malloc'd and must be freed by the caller.
int tinycc_kernel_image_build(const tinycc_result_t *res,
                              const uint8_t *boot_blob, size_t boot_len,
                              const uint8_t *tramp_blob, size_t tramp_len,
                              uint8_t **out, size_t *out_len,
                              tinycc_kernel_image_info_t *info);

#endif
