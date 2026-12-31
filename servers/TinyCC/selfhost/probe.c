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

    // Attribute preservation probe: stage-2/stage-3 must retain symbol
    // attributes (weak/visibility/section/aligned/entry), not silently drop
    // them due to a self-hosting codegen bug.
    const char *aprobe =
        "__attribute__((weak)) int wfn(void) { return 1; }\n"
        "__attribute__((visibility(\"hidden\"))) int hfn(void) { return 2; }\n"
        "__attribute__((section(\".probe_sec\"))) int sfn(void) { return 3; }\n"
        "__attribute__((aligned(64))) long ag = 7;\n"
        "__attribute__((entry)) int efn(void) { return 4; }\n"
        "int main(void) { return wfn() + hfn() + sfn() + (int)ag + efn(); }\n";
    tinycc_result_t ar;
    int arc = tinycc_compile(aprobe, &ar);
    if (arc == 0) {
        int ok = 0;
        for (size_t i = 0; i < ar.nsyms; i++) {
            const char *nm = ar.sym_names[i];
            if (strcmp(nm, "wfn") == 0) {
                if (ar.syms[i].binding == 1 &&
                    (ar.syms[i].flags & TINYCC_SYM_WEAK) != 0)
                    ok |= 1;
            } else if (strcmp(nm, "hfn") == 0) {
                if (ar.syms[i].visibility == 2)
                    ok |= 2;
            } else if (strcmp(nm, "sfn") == 0) {
                if (strcmp(ar.syms[i].section, ".probe_sec") == 0)
                    ok |= 4;
            } else if (strcmp(nm, "ag") == 0) {
                if ((ar.syms[i].addr % 64) == 0)
                    ok |= 8;
            } else if (strcmp(nm, "efn") == 0) {
                if ((ar.syms[i].flags & TINYCC_SYM_ENTRY) != 0 &&
                    ar.entry == ar.syms[i].addr)
                    ok |= 16;
            }
        }
        out->attr_ok = (ok == 31) ? 1UL : 0UL;
    } else {
        out->attr_ok = 0;
    }
    tinycc_result_free(&ar);
    out->magic = TINYCC_SH_MAGIC_PROBE;
    while (1) { }
    return rc != 0;
}
