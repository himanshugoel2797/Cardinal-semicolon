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

    // ---- Microkernel C dialect: capabilities and __must_check ---------------
    const char *cap_ok =
        "typedef __cap unsigned long cap_t;\n"
        "#define CAP_INVALID ((cap_t)0)\n"
        "cap_t pass(cap_t c) { return c; }\n"
        "int is_invalid(cap_t c) { return c == CAP_INVALID; }\n"
        "int main(void) { cap_t c = CAP_INVALID; c = pass(c); return is_invalid(c); }\n";
    CHECK_EQ_U(tinycc_compile(cap_ok, &res), 0);
    tinycc_result_free(&res);
    // No implicit int<->capability conversions.
    CHECK(tinycc_compile("typedef __cap unsigned long cap_t;\n"
                         "int main(void) { cap_t c = 1; return (int)c; }\n", &res) != 0);
    CHECK(res.err[0] != 0);
    tinycc_result_free(&res);
    CHECK(tinycc_compile("typedef __cap unsigned long cap_t;\n"
                         "int main(void) { cap_t c = ((cap_t)5); return c; }\n", &res) != 0);
    tinycc_result_free(&res);
    CHECK(tinycc_compile("typedef __cap unsigned long cap_t;\n"
                         "cap_t f(void) { return 1; }\nint main(void) { return 0; }\n", &res) != 0);
    tinycc_result_free(&res);
    CHECK_EQ_U(tinycc_compile("typedef __cap unsigned long cap_t;\n"
                              "int main(void) { cap_t c = ((cap_t)5); return (int)c; }\n", &res), 0);
    tinycc_result_free(&res);
    // Capability handles allocated from an integer counter need an explicit cast.
    CHECK_EQ_U(tinycc_compile(
        "typedef __cap unsigned long ipc_cap_t;\n"
        "static unsigned long next_handle = 1;\n"
        "ipc_cap_t alloc_handle(void) {\n"
        "  ipc_cap_t h = (ipc_cap_t)next_handle++;\n"
        "  if (h == ((ipc_cap_t)0)) h = (ipc_cap_t)next_handle++;\n"
        "  return h;\n"
        "}\n"
        "int main(void) { ipc_cap_t c = alloc_handle(); return c == ((ipc_cap_t)0); }\n",
        &res), 0);
    tinycc_result_free(&res);
    // Brace/list initializers, unary ops and pointer conversions are checked too.
    CHECK(tinycc_compile("typedef __cap unsigned long cap_t;\n"
                         "cap_t g = {1};\nint main(void) { return 0; }\n", &res) != 0);
    tinycc_result_free(&res);
    CHECK(tinycc_compile("typedef __cap unsigned long cap_t;\n"
                         "int main(void) { cap_t a[1] = {1}; return 0; }\n", &res) != 0);
    tinycc_result_free(&res);
    CHECK(tinycc_compile("typedef __cap unsigned long cap_t;\n"
                         "int main(void) { cap_t c = ((cap_t)1); c++; return 0; }\n", &res) != 0);
    tinycc_result_free(&res);
    CHECK(tinycc_compile("typedef __cap unsigned long cap_t;\n"
                         "int main(void) { cap_t c = ((cap_t)1); return -c; }\n", &res) != 0);
    tinycc_result_free(&res);
    CHECK(tinycc_compile("typedef __cap unsigned long cap_t;\n"
                         "int main(void) { cap_t c = ((cap_t)1); unsigned long *p = &c; return (int)*p; }\n",
                         &res) != 0);
    tinycc_result_free(&res);

    CHECK(tinycc_compile("__attribute__((must_check)) int f(void) { return 1; }\n"
                         "int main(void) { f(); return 0; }\n", &res) != 0);
    CHECK(res.err[0] != 0);
    tinycc_result_free(&res);
    CHECK_EQ_U(tinycc_compile("__attribute__((must_check)) int f(void) { return 1; }\n"
                              "int main(void) { int x = f(); return x; }\n", &res), 0);
    tinycc_result_free(&res);
    CHECK_EQ_U(tinycc_compile("__attribute__((must_check)) int f(void) { return 1; }\n"
                              "int main(void) { (void)f(); return 0; }\n", &res), 0);
    tinycc_result_free(&res);

    // ---- Attributes, symbol metadata, entry/export/weak/visibility ----------
    const char *attr_src =
        "__attribute__((weak)) int weak_fn(void) { return 1; }\n"
        "__attribute__((visibility(\"hidden\"))) int hidden_fn(void) { return 2; }\n"
        "__attribute__((section(\".custom_text\"))) int sec_fn(void) { return 3; }\n"
        "__attribute__((naked)) int naked_fn(void) { return 4; }\n"
        "__attribute__((interrupt)) int intr_fn(void) { return 5; }\n"
        "__attribute__((export(\"iface_export\"))) int exp_fn(void) { return 6; }\n"
        "__attribute__((entry)) int entry_fn(void) { return 7; }\n"
        "__attribute__((aligned(64))) long aligned_g = 9;\n"
        "__attribute__((aligned((4 * 1024)))) long big_aligned_g = 10;\n"
        "__attribute__((aligned(128))) int aligned_fn(void) { return 8; }\n"
        "__attribute__((section(\".custom_data\"))) long sec_g = 11;\n"
        "__attribute__((weak)) int weak_g = 13;\n"
        "int main(void) { return 0; }\n";
    CHECK_EQ_U(tinycc_compile(attr_src, &res), 0);
    if (res.elf != NULL) {
        uint64_t weak_addr = 0, entry_addr = 0, aligned_addr = 0;
        uint64_t sec_fn_addr = 0, sec_g_addr = 0, big_aligned_addr = 0;
        CHECK_EQ_U(tinycc_find_symbol(&res, "weak_fn", &weak_addr, NULL, NULL), 0);
        CHECK_EQ_U(tinycc_find_symbol(&res, "big_aligned_g", &big_aligned_addr, NULL, NULL), 0);
        CHECK_EQ_U(big_aligned_addr % 4096, 0);
        uint64_t aligned_fn_addr = 0;
        CHECK_EQ_U(tinycc_find_symbol(&res, "aligned_fn", &aligned_fn_addr, NULL, NULL), 0);
        CHECK_EQ_U(aligned_fn_addr % 128, 0);
        CHECK_EQ_U(tinycc_find_symbol(&res, "entry_fn", &entry_addr, NULL, NULL), 0);
        CHECK_EQ_U(tinycc_find_symbol(&res, "aligned_g", &aligned_addr, NULL, NULL), 0);
        CHECK_EQ_U(tinycc_find_symbol(&res, "sec_fn", &sec_fn_addr, NULL, NULL), 0);
        CHECK_EQ_U(tinycc_find_symbol(&res, "sec_g", &sec_g_addr, NULL, NULL), 0);
        CHECK_EQ_U(res.entry, entry_addr);
        CHECK_EQ_U(aligned_addr % 64, 0);
        int saw_weak = 0, saw_hidden = 0, saw_sec = 0, saw_naked = 0;
        int saw_intr = 0, saw_exp = 0, saw_entry = 0, saw_sec_g = 0;
        int saw_weak_g = 0;
        for (size_t i = 0; i < res.nsyms; i++) {
            const char *nm = res.sym_names[i];
            if (strcmp(nm, "weak_fn") == 0) {
                saw_weak = (res.syms[i].binding == 1) &&
                           ((res.syms[i].flags & TINYCC_SYM_WEAK) != 0);
            } else if (strcmp(nm, "hidden_fn") == 0) {
                saw_hidden = res.syms[i].visibility == 2;
            } else if (strcmp(nm, "sec_fn") == 0) {
                saw_sec = strcmp(res.syms[i].section, ".custom_text") == 0;
            } else if (strcmp(nm, "naked_fn") == 0) {
                uint64_t off = res.syms[i].addr - res.text_addr;
                saw_naked = ((res.syms[i].flags & TINYCC_SYM_NAKED) != 0) &&
                            off < res.text_len && res.text[off] != 0x55;
            } else if (strcmp(nm, "intr_fn") == 0) {
                saw_intr = (res.syms[i].flags & TINYCC_SYM_INTERRUPT) != 0;
            } else if (strcmp(nm, "exp_fn") == 0) {
                saw_exp = ((res.syms[i].flags & TINYCC_SYM_EXPORT) != 0) &&
                          strcmp(res.syms[i].export_name, "iface_export") == 0;
            } else if (strcmp(nm, "entry_fn") == 0) {
                saw_entry = (res.syms[i].flags & TINYCC_SYM_ENTRY) != 0;
            } else if (strcmp(nm, "sec_g") == 0) {
                saw_sec_g = strcmp(res.syms[i].section, ".custom_data") == 0;
            } else if (strcmp(nm, "weak_g") == 0) {
                saw_weak_g = (res.syms[i].binding == 1) &&
                             ((res.syms[i].flags & TINYCC_SYM_WEAK) != 0);
            }
        }
        CHECK(saw_weak);
        CHECK(saw_hidden);
        CHECK(saw_sec);
        CHECK(saw_naked);
        CHECK(saw_intr);
        CHECK(saw_exp);
        CHECK(saw_entry);
        CHECK(saw_sec_g);
        CHECK(saw_weak_g);

        // Section attributes are reflected in real ELF section headers.
        uint64_t shoff = rd64(res.elf + 40);
        int shnum = rd16(res.elf + 60);
        int shstrndx = rd16(res.elf + 62);
        uint64_t shstr_off = rd64(res.elf + shoff + (uint64_t)shstrndx * 64 + 24);
        int saw_ctext = 0, saw_cdata = 0;
        for (int i = 0; i < shnum; i++) {
            const uint8_t *sh = res.elf + shoff + (uint64_t)i * 64;
            uint32_t name_off = rd32(sh);
            const char *nm = (const char *)(res.elf + shstr_off + name_off);
            uint64_t addr = rd64(sh + 16);
            uint64_t sz = rd64(sh + 32);
            if (strcmp(nm, ".custom_text") == 0) {
                saw_ctext = sz > 0 && sec_fn_addr >= addr && sec_fn_addr < addr + sz;
            } else if (strcmp(nm, ".custom_data") == 0) {
                saw_cdata = sz > 0 && sec_g_addr >= addr && sec_g_addr < addr + sz;
            }
        }
        CHECK(saw_ctext);
        CHECK(saw_cdata);
    }
    tinycc_result_free(&res);
    CHECK(tinycc_compile("__attribute__((aligned(3))) int bad_align;\n"
                         "int main(void) { return 0; }\n", &res) != 0);
    tinycc_result_free(&res);

    // ---- Address-space qualifiers and __user dereference rejection -----------
    CHECK(tinycc_compile("int f(__user int *p) { return *p; }\n"
                         "int main(void) { return 0; }\n", &res) != 0);
    CHECK(res.err[0] != 0);
    tinycc_result_free(&res);
    CHECK(tinycc_compile("int f(__user int *p) { return (int)(long)p; }\n"
                         "int main(void) { return 0; }\n", &res) != 0);
    tinycc_result_free(&res);
    CHECK_EQ_U(tinycc_compile("int f(__user int *p) { return (int)__builtin_addrspace_raw(p); }\n"
                              "int main(void) { return 0; }\n", &res), 0);
    tinycc_result_free(&res);
    CHECK(tinycc_compile("int f(__user int *p) { int *q = p; return *q; }\n"
                         "int main(void) { return 0; }\n", &res) != 0);
    tinycc_result_free(&res);
    CHECK(tinycc_compile("int f(__user int *p) { int *q = (int *)p; return *q; }\n"
                         "int main(void) { return 0; }\n", &res) != 0);
    tinycc_result_free(&res);
    CHECK_EQ_U(tinycc_compile("int g(__user void *q) { (void)q; return 0; }\n"
                              "int f(__user int *p) { return g((__user void *)p); }\n"
                              "int main(void) { return 0; }\n", &res), 0);
    tinycc_result_free(&res);
    CHECK_EQ_U(tinycc_compile("int f(void) { __user int *p = (__user int *)0x1000; return p != 0; }\n"
                              "int main(void) { return 0; }\n", &res), 0);
    tinycc_result_free(&res);
    CHECK_EQ_U(tinycc_compile(
        "int f(__kernel int *p, __shared long *q, __dma char *r, __mmio int *m) {\n"
        "  return *p + (int)*q + *r + *m;\n"
        "}\nint main(void) { return 0; }\n", &res), 0);
    tinycc_result_free(&res);

    // ---- Per-core/TLS GS-relative addressing --------------------------------
    const char *gs_src =
        "__percore long pc_counter;\n"
        "__percore long pc_arr[4];\n"
        "struct GS { long x; };\n"
        "long read_gs(__percore long *p) { return *p; }\n"
        "long read_arr(void) { return pc_arr[1]; }\n"
        "long read_member(__percore struct GS *p) { return p->x; }\n"
        "long rmw_gs(__percore long *p) { return __atomic_fetch_add(p, 1, __ATOMIC_SEQ_CST); }\n"
        "int main(void) { return 0; }\n";
    CHECK_EQ_U(tinycc_compile(gs_src, &res), 0);
    if (res.elf != NULL) {
        CHECK(res.percore_len >= 5 * sizeof(long));
        int saw_percore = 0, saw_arr_percore = 0, saw_gs_load = 0, saw_gs_cmpxchg = 0;
        for (size_t i = 0; i < res.nsyms; i++) {
            if (strcmp(res.sym_names[i], "pc_counter") == 0) {
                saw_percore = ((res.syms[i].flags & TINYCC_SYM_PERCORE) != 0) &&
                              strcmp(res.syms[i].section, ".percore") == 0;
            } else if (strcmp(res.sym_names[i], "pc_arr") == 0) {
                saw_arr_percore = ((res.syms[i].flags & TINYCC_SYM_PERCORE) != 0) &&
                                  strcmp(res.syms[i].section, ".percore") == 0;
            }
        }
        for (size_t i = 0; i + 3 < res.text_len; i++) {
            if (res.text[i] == 0x65 && res.text[i + 1] == 0x48 &&
                res.text[i + 2] == 0x8B && res.text[i + 3] == 0x00) {
                saw_gs_load = 1;
            }
            if (i + 5 < res.text_len && res.text[i] == 0x65 &&
                res.text[i + 1] == 0xF0 && res.text[i + 2] == 0x48 &&
                res.text[i + 3] == 0x0F && res.text[i + 4] == 0xB1 &&
                res.text[i + 5] == 0x17) {
                saw_gs_cmpxchg = 1;
            }
        }
        CHECK(saw_percore);
        CHECK(saw_arr_percore);
        CHECK(saw_gs_load);
        CHECK(saw_gs_cmpxchg);
    }
    tinycc_result_free(&res);
    CHECK(tinycc_compile("int f(void) { __percore long a[2]; return 0; }\n"
                         "int main(void) { return 0; }\n", &res) != 0);
    tinycc_result_free(&res);

    // ---- Stack canary codegen -----------------------------------------------
    const char *canary_src =
        "int f(void) { char buf[16]; buf[0] = 7; return buf[0]; }\n"
        "int main(void) { return f(); }\n";
    CHECK_EQ_U(tinycc_compile(canary_src, &res), 0);
    if (res.elf != NULL) {
        int saw_ud2 = 0;
        for (size_t i = 0; i + 1 < res.text_len; i++) {
            if (res.text[i] == 0x0F && res.text[i + 1] == 0x0B) {
                saw_ud2 = 1;
                break;
            }
        }
        CHECK(saw_ud2);
    }
    tinycc_result_free(&res);

    // ---- Atomic, barrier and MMIO intrinsics compile ------------------------
    const char *atomic_src =
        "long ga;\n"
        "long f(long *p, long v) {\n"
        "  __atomic_store_n(p, v, __ATOMIC_RELEASE);\n"
        "  long a = __atomic_load_n(p, __ATOMIC_ACQUIRE);\n"
        "  long b = __atomic_fetch_add(p, 1, __ATOMIC_SEQ_CST);\n"
        "  long c = __atomic_add_fetch(p, 2, __ATOMIC_ACQ_REL);\n"
        "  long d = __atomic_exchange_n(p, 3, __ATOMIC_SEQ_CST);\n"
        "  long exp = 3;\n"
        "  int ok = __atomic_compare_exchange_n(p, &exp, 4, 0,\n"
        "                                       __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);\n"
        "  int cb = __sync_bool_compare_and_swap(p, 4, 5);\n"
        "  long cv = __sync_val_compare_and_swap(p, 5, 6);\n"
        "  __atomic_thread_fence(__ATOMIC_SEQ_CST);\n"
        "  __barrier();\n"
        "  return a + b + c + d + ok + cb + cv;\n"
        "}\n"
        "int mmio(volatile unsigned int *p) {\n"
        "  __builtin_mmio_write32(p, 0x12345678u);\n"
        "  return (int)__builtin_mmio_read32(p);\n"
        "}\n"
        "int main(void) { return (int)f(&ga, 7) + mmio((volatile unsigned int *)&ga); }\n";
    CHECK_EQ_U(tinycc_compile(atomic_src, &res), 0);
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
