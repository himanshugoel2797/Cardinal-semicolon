// Copyright (c) 2026 Himanshu Goel
// MIT License
//
// Stage-2 TinyCC driver. It compiles the embedded compiler sources (the same
// runtime + tinycc.c that stage-1 is built from, plus a tiny probe main) and
// leaves the stage-3 ELF in the shared output region for the in-OS test to load.

#include "tinycc_rt.h"
#include "tinycc.h"
#include "tinycc_selfhost.h"

static const char *sh_include(void *ctx, const char *name, int is_angle, size_t *len)
{
    (void)ctx;
    (void)is_angle;
    if (strcmp(name, "tinycc_rt.h") == 0) {
        *len = strlen(selfhost_tinycc_rt_h);
        return selfhost_tinycc_rt_h;
    }
    if (strcmp(name, "tinycc.h") == 0) {
        *len = strlen(selfhost_tinycc_h);
        return selfhost_tinycc_h;
    }
    if (strcmp(name, "tinycc_selfhost.h") == 0) {
        *len = strlen(selfhost_tinycc_selfhost_h);
        return selfhost_tinycc_selfhost_h;
    }
    return NULL;
}

static void sh_append(char *dst, const char *src, size_t *off)
{
    size_t n = strlen(src);
    memcpy(dst + *off, src, n);
    *off += n;
}

int main(void)
{
    tinycc_selfhost_result_t *out = (tinycc_selfhost_result_t *)TINYCC_SH_RESULT_ADDR;
    unsigned char *elf_dst = (unsigned char *)TINYCC_SH_ELF_ADDR;
    memset(out, 0, sizeof(*out));

    size_t total = strlen(selfhost_runtime_c) + strlen(selfhost_tinycc_c) +
                   strlen(selfhost_probe_c) + 8;
    char *src = (char *)malloc(total);
    if (src == NULL) {
        out->rc = 0xffffffffUL;
        memcpy(out->err, "out of memory building source", 29);
        out->magic = TINYCC_SH_MAGIC_STAGE2;
        while (1) { }
        return 1;
    }
    size_t off = 0;
    sh_append(src, selfhost_runtime_c, &off);
    src[off++] = '\n';
    sh_append(src, selfhost_tinycc_c, &off);
    src[off++] = '\n';
    sh_append(src, selfhost_probe_c, &off);
    src[off] = 0;

    tinycc_result_t res;
    int rc = tinycc_compile_ex(src, 0x400000UL, sh_include, NULL, &res);
    out->rc = (unsigned long)rc;
    out->heap_peak = (unsigned long)sh_peak_total;
    if (rc == 0) {
        out->elf_len = (unsigned long)res.elf_len;
        out->text_len = (unsigned long)res.text_len;
        out->data_len = (unsigned long)res.data_len;
        out->entry = (unsigned long)res.entry;
        unsigned long addr = 0;
        if (tinycc_find_symbol(&res, "main", &addr, NULL, NULL) == 0)
            out->main_addr = addr;
        if (res.elf_len <= (size_t)TINYCC_SH_MAX_ELF)
            memcpy(elf_dst, res.elf, res.elf_len);
        else
            out->rc = 0xfffffffeUL;
    } else {
        size_t el = strlen(res.err);
        if (el > 159) el = 159;
        memcpy(out->err, res.err, el);
        out->err[el] = 0;
        out->err_line = (unsigned long)res.line;
    }
    tinycc_result_free(&res);
    free(src);
    out->magic = TINYCC_SH_MAGIC_STAGE2;
    while (1) { }
    return rc != 0;
}
