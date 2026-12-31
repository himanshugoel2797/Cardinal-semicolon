// Copyright (c) 2026 Himanshu Goel
// MIT License
//
// Tiny driver linked into the stage-3 compiler. Stage-2 emits this together
// with the compiler core; running stage-3 compiles a small program and reports
// the result, proving the stage-2-generated compiler actually works.

#include "tinycc_rt.h"
#include "tinycc.h"
#include "tinycc_selfhost.h"

int main(void)
{
    tinycc_selfhost_result_t *out = (tinycc_selfhost_result_t *)TINYCC_SH_RESULT_ADDR;
    memset(out, 0, sizeof(*out));
    const char *probe =
        "int twice(int x) { return x * 2; }\n"
        "int main() { return twice(21); }\n";
    tinycc_result_t r;
    int rc = tinycc_compile(probe, &r);
    out->rc = (unsigned long)rc;
    if (rc == 0) {
        unsigned long addr = 0;
        out->elf_len = (unsigned long)r.elf_len;
        out->text_len = (unsigned long)r.text_len;
        out->data_len = (unsigned long)r.data_len;
        if (tinycc_find_symbol(&r, "main", &addr, NULL, NULL) == 0)
            out->main_addr = addr;
        out->entry = (r.elf_len > 4 && r.elf[0] == 0x7f && r.elf[1] == 'E' &&
                      r.elf[2] == 'L' && r.elf[3] == 'F') ? 1UL : 0UL;
    }
    tinycc_result_free(&r);
    out->magic = TINYCC_SH_MAGIC_PROBE;
    while (1) { }
    return rc != 0;
}
