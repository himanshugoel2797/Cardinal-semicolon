// Copyright (c) 2026 Himanshu Goel
// MIT License
//
// Host bootstrap tool: compile the kernel C amalgamation with TinyCC, assemble
// the boot/trampoline stubs with the tiny in-tree assembler, and emit a
// bootable kernel image.

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include "tinycc.h"
#include "tinycc_mini_asm.h"
#include "tinycc_kernel_image.h"
#include "tinycc_kernel_generated.h"

static const char *kernel_include(void *ctx, const char *name, int is_angle,
                                  size_t *len)
{
    (void)ctx;
    (void)is_angle;
    for (int i = 0; i < tinycc_kernel_file_count; i++) {
        if (strcmp(name, tinycc_kernel_files[i].name) == 0) {
            *len = strlen(tinycc_kernel_files[i].data);
            return tinycc_kernel_files[i].data;
        }
    }
    fprintf(stderr, "missing kernel include: %s\n", name);
    return NULL;
}

int main(int argc, char **argv)
{
    if (argc != 2) {
        fprintf(stderr, "usage: %s <out kernel-tinycc.bin>\n", argv[0]);
        return 1;
    }
    tinycc_asm_result_t asmres;
    if (tinycc_assemble_boot(tinycc_boot_asm, tinycc_trampoline_asm, &asmres) != 0) {
        fprintf(stderr, "boot assembler failed: %s (line %d)\n",
                asmres.err, asmres.err_line);
        tinycc_asm_result_free(&asmres);
        return 1;
    }
    tinycc_result_t res;
    int rc = tinycc_compile_ex(tinycc_kernel_src, 0xFFFFFFFF80200000ULL,
                               kernel_include, NULL, &res);
    if (rc != 0) {
        fprintf(stderr, "TinyCC kernel compile failed: %s (line %d)\n",
                res.err, res.line);
        tinycc_result_free(&res);
        tinycc_asm_result_free(&asmres);
        return 1;
    }
    uint8_t *image = NULL;
    size_t image_len = 0;
    tinycc_kernel_image_info_t info;
    rc = tinycc_kernel_image_build(&res, &asmres, &image, &image_len, &info);
    tinycc_result_free(&res);
    tinycc_asm_result_free(&asmres);
    if (rc != 0) {
        fprintf(stderr, "TinyCC kernel image build failed\n");
        return 1;
    }
    FILE *f = fopen(argv[1], "wb");
    if (f == NULL) {
        perror(argv[1]);
        free(image);
        return 1;
    }
    if (fwrite(image, 1, image_len, f) != image_len) {
        perror(argv[1]);
        fclose(f);
        free(image);
        return 1;
    }
    fclose(f);
    printf("TinyCC kernel image: %s (%zu bytes), entry=%llx main=%llx end_phys=%llx\n",
           argv[1], image_len, (unsigned long long)info.entry,
           (unsigned long long)info.main_addr,
           (unsigned long long)info.kernel_end_phys);
    free(image);
    return 0;
}
