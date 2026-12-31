// Copyright (c) 2026 Himanshu Goel
// MIT License
//
// Host-side tests for TinyCC's compile pipeline and ELF writer. These don't
// execute x86-64 code (the in-OS SysTest suite does that); they verify parsing,
// codegen metadata, ELF structure, symbols, includes, and error handling fast
// without QEMU.

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdlib.h>

#include "test_framework.h"
#include "tinycc.h"
#include "tinycc_selfhost_generated.h"
#include "tinycc_kernel_generated.h"
#include "tinycc_mini_asm.h"

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | ((uint16_t)p[1] << 8)); }
static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t rd64(const uint8_t *p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) v |= (uint64_t)p[i] << (8 * i);
    return v;
}

static const char *host_include(void *ctx, const char *name, int is_angle, size_t *len)
{
    (void)ctx;
    (void)is_angle;
    if (strcmp(name, "defs.h") == 0) {
        static const char defs[] =
            "#define BASE 10\n"
            "#define MUL(a, b) ((a) * (b))\n";
        *len = sizeof(defs) - 1;
        return defs;
    }
    if (strcmp(name, "more.h") == 0) {
        static const char more[] =
            "#include \"defs.h\"\n"
            "struct Pair { int a; unsigned b : 5; };\n"
            "int helper(int x) { return x + BASE; }\n";
        *len = sizeof(more) - 1;
        return more;
    }
    return NULL;
}

static const char *kernel_host_include(void *ctx, const char *name,
                                       int is_angle, size_t *len)
{
    (void)ctx;
    (void)is_angle;
    for (int i = 0; i < tinycc_kernel_file_count; i++) {
        if (strcmp(name, tinycc_kernel_files[i].name) == 0) {
            *len = strlen(tinycc_kernel_files[i].data);
            return tinycc_kernel_files[i].data;
        }
    }
    return NULL;
}

static const char *selfhost_host_include(void *ctx, const char *name,
                                          int is_angle, size_t *len)
{
    (void)ctx;
    (void)is_angle;
    if (strcmp(name, "tinycc_rt.h") == 0) {
        *len = strlen(tinycc_selfhost_rt_h);
        return tinycc_selfhost_rt_h;
    }
    if (strcmp(name, "tinycc.h") == 0) {
        *len = strlen(tinycc_selfhost_tinycc_h);
        return tinycc_selfhost_tinycc_h;
    }
    if (strcmp(name, "tinycc_selfhost.h") == 0) {
        *len = strlen(tinycc_selfhost_selfhost_h);
        return tinycc_selfhost_selfhost_h;
    }
    return NULL;
}

void test_tinycc(void)
{
    tinycc_result_t res;
    const char *src =
        "int add(int a, int b) { return a + b; }\n"
        "int main() { return add(40, 2); }\n";
    CHECK_EQ_U(tinycc_compile(src, &res), 0);
    CHECK(res.elf != NULL);
    if (res.elf != NULL) {
        CHECK_EQ_U(res.elf[0], 0x7F);
        CHECK_EQ_U(res.elf[1], 'E');
        CHECK_EQ_U(res.elf[2], 'L');
        CHECK_EQ_U(res.elf[3], 'F');
        CHECK_EQ_U(res.elf[4], 2); // ELFCLASS64
        CHECK_EQ_U(rd16(res.elf + 16), 2); // ET_EXEC
        CHECK_EQ_U(rd16(res.elf + 18), 62); // EM_x86_64
        CHECK_EQ_U(rd16(res.elf + 58), 64); // shentsize
        CHECK_EQ_U(rd16(res.elf + 60), 5);  // shnum (text/data/bss/shstrtab + null)
        CHECK_EQ_U(rd64(res.elf + 24), res.entry);
        CHECK(res.entry >= res.text_addr && res.entry < res.text_addr + res.text_len);
        uint64_t addr = 0, size = 0;
        int kind = 0;
        CHECK_EQ_U(tinycc_find_symbol(&res, "add", &addr, &size, &kind), 0);
        CHECK_EQ_U(kind, 1);
        CHECK(addr >= res.text_addr && addr < res.text_addr + res.text_len);
        CHECK_EQ_U(tinycc_find_symbol(&res, "main", &addr, &size, &kind), 0);
        CHECK_EQ_U(tinycc_find_symbol(&res, "missing", &addr, &size, &kind) != 0, 1);
    }
    tinycc_result_free(&res);

    // Includes, macros, structs/bitfields and designated initializers.
    const char *complex =
        "#include \"defs.h\"\n"
        "#include <more.h>\n"
        "struct Pair gp = { .a = 1, .b = 7 };\n"
        "int main() { struct Pair p = { .a = 2, .b = 3 }; return helper(MUL(2, 3)) + p.b + gp.b; }\n";
    CHECK_EQ_U(tinycc_compile_ex(complex, 0x400000ULL, host_include, NULL, &res), 0);
    if (res.elf != NULL) {
        uint64_t addr = 0;
        CHECK_EQ_U(tinycc_find_symbol(&res, "main", &addr, NULL, NULL), 0);
        CHECK_EQ_U(tinycc_find_symbol(&res, "helper", &addr, NULL, NULL), 0);
    }
    tinycc_result_free(&res);

    const char *advanced =
        "#define CAT(a, b) a ## b\n"
        "#define STR(x) #x\n"
        "#define LOG(f, ...) f(__VA_ARGS__)\n"
        "_Bool gb = 7;\n"
        "struct BF { unsigned a : 3; };\n"
        "int add2(int a, int b) { return a + b; }\n"
        "int main() {\n"
        "  int CAT(var, 1) = LOG(add2, 2, 3);\n"
        "  return var1 + __builtin_expect(gb, 1) + (int)(long)STR(x)[0]\n"
        "       + __builtin_offsetof(struct BF, a) + __LINE__;\n"
        "}\n";
    CHECK_EQ_U(tinycc_compile(advanced, &res), 0);
    if (res.elf != NULL) {
        uint64_t addr = 0;
        CHECK_EQ_U(tinycc_find_symbol(&res, "main", &addr, NULL, NULL), 0);
    }
    tinycc_result_free(&res);

    CHECK(tinycc_compile_ex("#include \"nope.h\"\nint main(){return 0;}\n",
                            0x400000ULL, host_include, NULL, &res) != 0);
    CHECK(res.err[0] != 0);
    tinycc_result_free(&res);

    CHECK(tinycc_compile("int main() { return missing; }", &res) != 0);
    CHECK(res.err[0] != 0);
    tinycc_result_free(&res);

    CHECK(tinycc_compile("_Static_assert(0, \"bad\"); int main(){return 0;}", &res) != 0);
    tinycc_result_free(&res);

    // Stage-1 must be able to compile the embedded stage-2 compiler source
    // (the same source the in-OS selfhost bootstrap test uses).
    CHECK_EQ_U(tinycc_compile_ex(tinycc_selfhost_stage2_src, 0x400000ULL,
                                 selfhost_host_include, NULL, &res), 0);
    if (res.elf != NULL) {
        uint64_t addr = 0;
        CHECK_EQ_U(tinycc_find_symbol(&res, "tinycc_compile_ex", &addr, NULL, NULL), 0);
        CHECK_EQ_U(tinycc_find_symbol(&res, "main", &addr, NULL, NULL), 0);
    }
    tinycc_result_free(&res);

    // The tiny focused assembler reproduces the boot/trampoline blobs.
    tinycc_asm_result_t ar;
    CHECK_EQ_U(tinycc_assemble_boot(tinycc_boot_asm, tinycc_trampoline_asm, &ar), 0);
    CHECK_EQ_U(ar.boot_len, 411);
    CHECK_EQ_U(ar.tramp_len, 238);
    CHECK_EQ_U(ar.entry, 0x10002eULL);
    CHECK_EQ_U(ar.nrelocs, 3);
    if (ar.nrelocs == 3) {
        CHECK(strcmp(ar.relocs[0].name, "main") == 0);
        CHECK_EQ_U(ar.relocs[0].target, 0);
        CHECK_EQ_U(ar.relocs[0].offset, 0x18c);
        CHECK(strcmp(ar.relocs[1].name, "tramp_stack") == 0);
        CHECK_EQ_U(ar.relocs[1].target, 1);
        CHECK_EQ_U(ar.relocs[1].offset, 0x4e);
        CHECK(strcmp(ar.relocs[2].name, "smp_bootstrap") == 0);
        CHECK_EQ_U(ar.relocs[2].target, 1);
        CHECK_EQ_U(ar.relocs[2].offset, 0x58);
    }
    tinycc_asm_result_free(&ar);

    // The real kernel/common C amalgamation compiles with the kernel dialect;
    // large zero-initialized arrays (bootstrap_alloc_area) live in .bss.
    CHECK_EQ_U(tinycc_compile_ex(tinycc_kernel_src, 0x400000ULL,
                                 kernel_host_include, NULL, &res), 0);
    if (res.elf != NULL) {
        uint64_t addr = 0, size = 0;
        int kind = 0;
        CHECK(res.bss_len >= 128UL * 1024 * 1024);
        CHECK(res.elf_len < 4UL * 1024 * 1024);
        CHECK_EQ_U(tinycc_find_symbol(&res, "main", &addr, &size, &kind), 0);
        CHECK_EQ_U(tinycc_find_symbol(&res, "elf_load", &addr, NULL, NULL), 0);
        CHECK_EQ_U(tinycc_find_symbol(&res, "bootstrap_alloc_area",
                                      &addr, &size, &kind), 0);
        CHECK_EQ_U(kind, 2);
        CHECK_EQ_U(size, 128UL * 1024 * 1024);
        CHECK(addr >= res.bss_addr && addr + size <= res.bss_addr + res.bss_len);
    }
    tinycc_result_free(&res);
}
