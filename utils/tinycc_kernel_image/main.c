// Copyright (c) 2026 Himanshu Goel
// MIT License
//
// Host bootstrap tool: compile the kernel C amalgamation with TinyCC, combine
// it with the boot/trampoline assembly blobs from the normal kernel ELF, and
// emit a bootable kernel image.

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include "tinycc.h"
#include "tinycc_kernel_image.h"
#include "tinycc_kernel_generated.h"

static uint8_t *read_file(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    if (f == NULL)
        return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *b = (uint8_t *)malloc((size_t)n);
    if (b == NULL || fread(b, 1, (size_t)n, f) != (size_t)n) {
        fclose(f);
        free(b);
        return NULL;
    }
    fclose(f);
    *len = (size_t)n;
    return b;
}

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

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t rd64(const uint8_t *p)
{
    uint64_t v = 0;
    for (int i = 0; i < 8; i++)
        v |= (uint64_t)p[i] << (8 * i);
    return v;
}

static int extract_blob(const uint8_t *elf, size_t elf_len, const char *want,
                        uint8_t **out, size_t *out_len)
{
    if (elf_len < 64 || elf[0] != 0x7f || elf[1] != 'E' ||
        elf[2] != 'L' || elf[3] != 'F')
        return -1;
    uint64_t shoff = rd64(elf + 40);
    uint16_t shentsize = rd16(elf + 58);
    uint16_t shnum = rd16(elf + 60);
    uint16_t shstrndx = rd16(elf + 62);
    if (shentsize != 64 || shstrndx >= shnum ||
        shoff + (uint64_t)shnum * 64 > elf_len)
        return -1;
    uint64_t str_sh = shoff + (uint64_t)shstrndx * 64;
    uint64_t str_off = rd64(elf + str_sh + 24);
    uint64_t str_size = rd64(elf + str_sh + 32);
    if (str_off + str_size > elf_len)
        return -1;
    for (uint16_t i = 0; i < shnum; i++) {
        uint64_t sh = shoff + (uint64_t)i * 64;
        uint32_t name_off = rd32(elf + sh);
        if (name_off >= str_size)
            continue;
        const char *name = (const char *)elf + str_off + name_off;
        if (strcmp(name, want) != 0)
            continue;
        uint64_t off = rd64(elf + sh + 24);
        uint64_t size = rd64(elf + sh + 32);
        if (off + size > elf_len)
            return -1;
        uint8_t *b = (uint8_t *)malloc((size_t)size);
        if (b == NULL)
            return -1;
        memcpy(b, elf + off, (size_t)size);
        *out = b;
        *out_len = (size_t)size;
        return 0;
    }
    return -1;
}

int main(int argc, char **argv)
{
    if (argc != 3) {
        fprintf(stderr, "usage: %s <boot-linked kernel.bin> <out kernel-tinycc.bin>\n", argv[0]);
        return 1;
    }
    size_t src_elf_len = 0;
    uint8_t *src_elf = read_file(argv[1], &src_elf_len);
    if (src_elf == NULL) {
        perror(argv[1]);
        return 1;
    }
    uint8_t *boot_blob = NULL, *tramp_blob = NULL;
    size_t boot_len = 0, tramp_len = 0;
    if (extract_blob(src_elf, src_elf_len, ".multiboot", &boot_blob, &boot_len) != 0 ||
        extract_blob(src_elf, src_elf_len, ".trampoline_code", &tramp_blob, &tramp_len) != 0) {
        fprintf(stderr, "failed to extract boot/trampoline blobs from %s\n", argv[1]);
        free(src_elf);
        return 1;
    }
    free(src_elf);

    tinycc_result_t res;
    int rc = tinycc_compile_ex(tinycc_kernel_src, 0xFFFFFFFF80200000ULL,
                               kernel_include, NULL, &res);
    if (rc != 0) {
        fprintf(stderr, "TinyCC kernel compile failed: %s (line %d)\n",
                res.err, res.line);
        tinycc_result_free(&res);
        free(boot_blob);
        free(tramp_blob);
        return 1;
    }
    uint8_t *image = NULL;
    size_t image_len = 0;
    tinycc_kernel_image_info_t info;
    rc = tinycc_kernel_image_build(&res, boot_blob, boot_len,
                                   tramp_blob, tramp_len,
                                   &image, &image_len, &info);
    tinycc_result_free(&res);
    free(boot_blob);
    free(tramp_blob);
    if (rc != 0) {
        fprintf(stderr, "TinyCC kernel image build failed\n");
        return 1;
    }
    FILE *f = fopen(argv[2], "wb");
    if (f == NULL || fwrite(image, 1, image_len, f) != image_len) {
        perror(argv[2]);
        fclose(f);
        free(image);
        return 1;
    }
    fclose(f);
    printf("TinyCC kernel image: %s (%zu bytes), entry=%llx main=%llx end_phys=%llx\n",
           argv[2], image_len, (unsigned long long)info.entry,
           (unsigned long long)info.main_addr,
           (unsigned long long)info.kernel_end_phys);
    free(image);
    return 0;
}
