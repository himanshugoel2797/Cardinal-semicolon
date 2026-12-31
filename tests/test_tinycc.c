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
#include "tinycc_kernel_image.h"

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

// ---------------------------------------------------------------------------
// Extended host-side test helpers
// ---------------------------------------------------------------------------

static int compile_ok_src(const char *src)
{
    tinycc_result_t res;
    int rc = tinycc_compile(src, &res);
    tinycc_result_free(&res);
    return rc;
}

static int compile_ok_ex_src(const char *src, uint64_t base,
                             tinycc_include_fn inc)
{
    tinycc_result_t res;
    int rc = tinycc_compile_ex(src, base, inc, NULL, &res);
    tinycc_result_free(&res);
    return rc;
}

// Returns 1 iff compilation fails cleanly with a non-empty error (optionally
// containing needle) and leaves no partial result allocations behind.
static int compile_fails_src(const char *src, const char *needle)
{
    tinycc_result_t res;
    int rc = tinycc_compile(src, &res);
    int ok = (rc != 0);
    if (ok) {
        if (res.err[0] == 0)
            ok = 0;
        if (needle != NULL && strstr(res.err, needle) == NULL)
            ok = 0;
        if (res.elf != NULL || res.text != NULL || res.data != NULL ||
            res.syms != NULL || res.sym_names != NULL || res.nsyms != 0)
            ok = 0;
    }
    tinycc_result_free(&res);
    return ok;
}

static int compile_fails_ex_src(const char *src, tinycc_include_fn inc,
                                const char *needle)
{
    tinycc_result_t res;
    int rc = tinycc_compile_ex(src, 0x400000ULL, inc, NULL, &res);
    int ok = (rc != 0) && res.err[0] != 0;
    if (ok && needle != NULL && strstr(res.err, needle) == NULL)
        ok = 0;
    tinycc_result_free(&res);
    return ok;
}

static const tinycc_symbol_t *find_sym(const tinycc_result_t *res,
                                       const char *name)
{
    if (res == NULL)
        return NULL;
    for (size_t i = 0; i < res->nsyms; i++)
        if (strcmp(res->sym_names[i], name) == 0)
            return &res->syms[i];
    return NULL;
}

static int has_bytes(const uint8_t *hay, size_t n,
                     const uint8_t *needle, size_t m)
{
    if (m == 0 || n < m)
        return 0;
    for (size_t i = 0; i + m <= n; i++) {
        if (memcmp(hay + i, needle, m) == 0)
            return 1;
    }
    return 0;
}

static int has_u32_le(const uint8_t *buf, size_t n, uint32_t v)
{
    uint8_t p[4];
    for (int i = 0; i < 4; i++)
        p[i] = (uint8_t)(v >> (8 * i));
    return has_bytes(buf, n, p, 4);
}

static int has_u64_le(const uint8_t *buf, size_t n, uint64_t v)
{
    uint8_t p[8];
    for (int i = 0; i < 8; i++)
        p[i] = (uint8_t)(v >> (8 * i));
    return has_bytes(buf, n, p, 8);
}

static const uint8_t *elf_find_section(const tinycc_result_t *res,
                                       const char *name)
{
    if (res == NULL || res->elf == NULL || res->elf_len < 64)
        return NULL;
    uint64_t shoff = rd64(res->elf + 40);
    int shnum = rd16(res->elf + 60);
    int shstrndx = rd16(res->elf + 62);
    if (shoff == 0 || shnum <= 0 || shstrndx <= 0 || shstrndx >= shnum)
        return NULL;
    if (shoff + (uint64_t)shnum * 64 > res->elf_len)
        return NULL;
    uint64_t shstr_off = rd64(res->elf + shoff + (uint64_t)shstrndx * 64 + 24);
    if (shstr_off >= res->elf_len)
        return NULL;
    for (int i = 0; i < shnum; i++) {
        const uint8_t *sh = res->elf + shoff + (uint64_t)i * 64;
        uint32_t name_off = rd32(sh);
        if (shstr_off + name_off >= res->elf_len)
            continue;
        const char *nm = (const char *)(res->elf + shstr_off + name_off);
        if (strcmp(nm, name) == 0)
            return sh;
    }
    return NULL;
}

// ---------------------------------------------------------------------------
// Lexer / parser / declarations
// ---------------------------------------------------------------------------

static void test_tinycc_lexer_parser(void)
{
    // Comments, comment markers inside strings, and trailing/inline comments.
    CHECK_EQ_U(compile_ok_src(
        "/* leading\n * multi-line\n */\n"
        "// line comment\n"
        "char *msg = \"/* not a comment */ // still string\";\n"
        "int main(void) {\n"
        "  int x = 1; // trailing\n"
        "  /* inline */ x += 2;\n"
        "  return x + msg[0] + (int)'A';\n"
        "}\n"), 0);

    // Character escapes, hex/decimal integer literals and suffixes.
    CHECK_EQ_U(compile_ok_src(
        "_Static_assert('A' == 65, \"\");\n"
        "_Static_assert('\\101' == 65, \"\");\n"
        "_Static_assert('\\x42' == 66, \"\");\n"
        "_Static_assert('\\n' == 10 && '\\t' == 9 && '\\r' == 13, \"\");\n"
        "_Static_assert('\\a' == 7 && '\\b' == 8 && '\\f' == 12 && '\\v' == 11, \"\");\n"
        "_Static_assert('\\?' == 63 && '\\\\' == 92 && '\\'' == 39, \"\");\n"
        "_Static_assert('\\0' == 0, \"\");\n"
        "_Static_assert(0xDEADBEEFUL == 3735928559UL, \"\");\n"
        "_Static_assert(1234567890LL == 1234567890, \"\");\n"
        "int main(void) {\n"
        "  return '\\n' + '\\t' + '\\r' + '\\a' + '\\b' + '\\f' + '\\v'\n"
        "       + '\\?' + '\\\\' + '\\'' + '\\\"' + '\\0' + '\\101' + '\\x42';\n"
        "}\n"), 0);

    // String escapes and embedded NUL byte in a global char array.
    tinycc_result_t res;
    CHECK_EQ_U(tinycc_compile(
        "char s[] = \"A\\nB\\x43\\101\\0D\";\n"
        "int main(void) { return s[0]; }\n", &res), 0);
    if (res.elf != NULL) {
        const tinycc_symbol_t *s = find_sym(&res, "s");
        CHECK(s != NULL);
        if (s != NULL) {
            CHECK_EQ_U(s->kind, 2);
            CHECK_EQ_U(s->size, 8);
            CHECK(s->addr >= res.data_addr);
            size_t off = (size_t)(s->addr - res.data_addr);
            CHECK(off + 8 <= res.data_len);
            if (off + 8 <= res.data_len) {
                static const uint8_t expect[8] = {65, 10, 66, 67, 65, 0, 68, 0};
                CHECK(memcmp(res.data + off, expect, 8) == 0);
            }
        }
    }
    tinycc_result_free(&res);

    // String literal concatenation.
    CHECK_EQ_U(tinycc_compile(
        "char *s = \"car\" \"dinal\";\n"
        "int main(void) { return s[0]; }\n", &res), 0);
    if (res.elf != NULL) {
        int found = 0;
        for (size_t i = 0; i + 8 <= res.data_len; i++)
            if (memcmp(res.data + i, "cardinal", 8) == 0)
                found = 1;
        CHECK(found);
    }
    tinycc_result_free(&res);

    // Operator precedence and constant-expression folding.
    CHECK_EQ_U(compile_ok_src(
        "_Static_assert(2 + 3 * 4 == 14, \"\");\n"
        "_Static_assert((2 + 3) * 4 == 20, \"\");\n"
        "_Static_assert(1 << 2 + 1 == 8, \"\");\n"
        "_Static_assert((1 << 2) + 1 == 5, \"\");\n"
        "_Static_assert((1 | 2 & 3) == 3, \"\");\n"
        "_Static_assert(((1 | 2) & 3) == 3, \"\");\n"
        "_Static_assert((1 ? 2 : 3) == 2 && (0 ? 2 : 3) == 3, \"\");\n"
        "_Static_assert(-1 < 1, \"\");\n"
        "_Static_assert(7 / 2 == 3, \"\");\n"
        "_Static_assert(-7 / 2 == -3, \"\");\n"
        "_Static_assert(-7 % 2 == -1, \"\");\n"
        "_Static_assert(7 % -2 == 1, \"\");\n"
        "_Static_assert(1L << 40 == 1099511627776L, \"\");\n"
        "int main(void) { return 0; }\n"), 0);

    // Assignment operators, unary operators, pre/post increment and comma.
    CHECK_EQ_U(compile_ok_src(
        "int main(void) {\n"
        "  int a = 10, b = 3;\n"
        "  a += b; a -= 1; a *= 2; a /= 3; a %= 5;\n"
        "  a &= 7; a |= 8; a ^= 1; a <<= 1; a >>= 1;\n"
        "  int c = a++ + ++a + b-- - --b;\n"
        "  int d = -c + +b + ~a + !a;\n"
        "  int e = (a = 4, b = 5, a + b);\n"
        "  return c + d + e;\n"
        "}\n"), 0);

    // Control flow: if/else, while, for, do/while, switch fallthrough,
    // break/continue and goto (forward and backward).
    CHECK_EQ_U(compile_ok_src(
        "int f(int x) {\n"
        "  int s = 0; int i = 0;\n"
        "  while (i < 10) {\n"
        "    i++;\n"
        "    if (i % 2 == 0) continue;\n"
        "    if (i > 7) break;\n"
        "    s += i;\n"
        "  }\n"
        "  for (int j = 0; j < 4; j++) s += j;\n"
        "  int k = 0; do { k++; } while (k < 3);\n"
        "  switch (x) {\n"
        "    case 0: s += 1;\n"
        "    case 1: s += 2; break;\n"
        "    case 2: s += 4; break;\n"
        "    default: s += 8;\n"
        "  }\n"
        "  int t = (x > 0) ? x : -x;\n"
        "  int b = (1 << 4) + (255 >> 2) + (5 & 3) + (5 | 2) + (5 ^ 1);\n"
        "  int l = !0 + (0 && f(1)) + (1 || f(1));\n"
        "  goto done;\n"
        "done:\n"
        "  return s + k + t + b + l + i;\n"
        "}\n"
        "int main(void) { return f(2); }\n"), 0);

    // Typedefs, tagged/forward structs, unions, enums, bitfields, arrays,
    // pointers, function pointers, sizeof/alignof/offsetof.
    CHECK_EQ_U(compile_ok_src(
        "typedef int I, *IP;\n"
        "typedef struct Node Node;\n"
        "struct Node { int v; Node *next; };\n"
        "union U { int i; char c[4]; };\n"
        "enum Color { RED, GREEN = 5, BLUE, SHIFTED = (1 << 3) };\n"
        "struct Bits { unsigned a : 3; unsigned b : 5; unsigned c : 8; int d : 4; int e; };\n"
        "struct In { short a; char b; };\n"
        "struct Out { struct In in; int c; };\n"
        "_Static_assert(sizeof(enum Color) == 4, \"enum\");\n"
        "_Static_assert(RED == 0 && GREEN == 5 && BLUE == 6 && SHIFTED == 8, \"enumv\");\n"
        "_Static_assert(sizeof(struct Bits) == 8, \"bits\");\n"
        "_Static_assert(__builtin_offsetof(struct Bits, e) == 4, \"bitsoff\");\n"
        "_Static_assert(sizeof(struct In) == 4, \"in\");\n"
        "_Static_assert(sizeof(struct Out) == 8, \"out\");\n"
        "_Static_assert(__builtin_offsetof(struct Out, c) == 4, \"outoff\");\n"
        "_Static_assert(_Alignof(long) == 8 && alignof(short) == 2, \"align\");\n"
        "_Static_assert(sizeof(union U) == 4, \"union\");\n"
        "_Static_assert(sizeof(void *) == 8, \"ptr\");\n"
        "_Static_assert(sizeof(int (*)(int, int)) == 8, \"fp\");\n"
        "int add(int a, int b) { return a + b; }\n"
        "int (*gfp)(int, int) = add;\n"
        "int main(void) {\n"
        "  Node n1; Node n2; n1.v = 1; n1.next = &n2; n2.v = 2; n2.next = 0;\n"
        "  union U u; u.i = 0x01020304;\n"
        "  int a[2][3];\n"
        "  _Static_assert(sizeof(a) == 24, \"2d\");\n"
        "  _Static_assert(sizeof a == 24, \"2d-noparen\");\n"
        "  int (*fp)(int, int) = gfp;\n"
        "  return n1.next->v + u.c[0] + fp(2, 3) + (int)sizeof a;\n"
        "}\n"), 0);

    // _Generic selection (matching and default).
    CHECK_EQ_U(compile_ok_src(
        "int main(void) {\n"
        "  int i = 0; char c = 0; long l = 0; short s = 0;\n"
        "  return _Generic(i, int: 1, default: 4)\n"
        "       + _Generic(c, char: 2, default: 4) * 10\n"
        "       + _Generic(l, long: 3, default: 4) * 100\n"
        "       + _Generic(s, short: 5, default: 4) * 1000;\n"
        "}\n"), 0);

    // _Alignas / aligned globals and locals compile.
    CHECK_EQ_U(compile_ok_src(
        "_Alignas(32) int ga;\n"
        "int __attribute__((aligned(64))) gb;\n"
        "int main(void) {\n"
        "  _Alignas(32) int x = 1;\n"
        "  _Alignas(long) char y = 2;\n"
        "  typeof(int) z = 3;\n"
        "  return x + y + z;\n"
        "}\n"), 0);

    // Lexer error paths.
    CHECK(compile_fails_src("int main(void) { return 0x; }\n", "bad hex literal"));
    CHECK(compile_fails_src("int main(void) { return 'ab'; }\n", "bad char literal"));
    CHECK(compile_fails_src("int main(void) { return ''; }\n", "bad char literal"));
    CHECK(compile_fails_src("char *s = \"abc;\nint main(void){return 0;}\n",
                            "unterminated string literal"));
    CHECK(compile_fails_src("int main(void) { /* abc }\n",
                            "unterminated block comment"));
    CHECK(compile_fails_src("int main(void) { return @; }\n",
                            "unexpected character"));

    // Parser / semantic error paths.
    CHECK(compile_fails_src("int main(void) { int x = 1 return x; }\n",
                            "expected punctuator"));
    CHECK(compile_fails_src("int main(void) { { return 0; }\n",
                            "expected punctuator"));
    CHECK(compile_fails_src("int main(void) { return 1 + ; }\n",
                            "expected expression"));
    CHECK(compile_fails_src("int main(void) { return missing; }\n",
                            "undefined global variable"));
    CHECK(compile_fails_src("int main(void) { return 1(2); }\n",
                            "called object is not a function"));
    CHECK(compile_fails_src("int main(void) { int x = 1; return *x; }\n",
                            "dereference of non-pointer"));
    CHECK(compile_fails_src("int main(void) { return &1; }\n",
                            "address-of requires an lvalue"));
    CHECK(compile_fails_src("struct B { int a : 3; };\n"
                            "int main(void) { struct B b; return (int)&b.a; }\n",
                            "address-of requires an lvalue"));
    CHECK(compile_fails_src("int main(void) { int x; return x.y; }\n",
                            "member access on non-struct"));
    CHECK(compile_fails_src("struct S { int a; };\n"
                            "int main(void) { struct S s; return s.b; }\n",
                            "unknown struct member"));
    CHECK(compile_fails_src("struct S { int a; };\n"
                            "int main(void) { struct S s; return s->a; }\n",
                            "-> requires a pointer to struct"));
    CHECK(compile_fails_src("int main(void) { 1 = 2; }\n",
                            "assignment target is not an lvalue"));
    CHECK(compile_fails_src("int main(void) { int x = 1; return (x + 1)++; }\n",
                            "operand of ++/-- is not an lvalue"));
    CHECK(compile_fails_src("int main(void) { int x = 1; return x[0]; }\n",
                            "subscripted value is not a pointer/array"));
    CHECK(compile_fails_src("int main(void) { int n = 3; int a[n]; return 0; }\n",
                            "array size must be a constant expression"));
    CHECK(compile_fails_src("int main(void) { int a[-1]; return 0; }\n",
                            "array size out of range"));
    CHECK(compile_fails_src("int a[1][2][3][4][5]; int main(void){return 0;}\n",
                            "too many array dimensions"));
    CHECK(compile_fails_src("int main(void) { int a[]; return 0; }\n",
                            "incomplete array type needs string initializer"));
    CHECK(compile_fails_src("int main(void) { goto nope; }\n",
                            "goto to undefined label"));
    CHECK(compile_fails_src("int main(void) { break; }\n", "break outside loop"));
    CHECK(compile_fails_src("int main(void) { continue; }\n",
                            "continue outside loop"));
    CHECK(compile_fails_src("int main(void) { case 1: return 0; }\n",
                            "case outside switch"));
    CHECK(compile_fails_src("int main(void) { default: return 0; }\n",
                            "default outside switch"));
    CHECK(compile_fails_src("struct B { unsigned a : 33; };\n"
                            "int main(void){return 0;}\n",
                            "bitfield wider than storage unit"));
    CHECK(compile_fails_src("struct __attribute__((packed)) B { unsigned a : 3; };\n"
                            "int main(void){return 0;}\n",
                            "packed bitfields unsupported"));
    CHECK(compile_fails_src("union U { int n; char d[]; };\n"
                            "int main(void){return 0;}\n",
                            "flexible array member in union"));
    CHECK(compile_fails_src("struct S { char d[]; int n; };\n"
                            "int main(void){return 0;}\n",
                            "flexible array member must be last"));
    CHECK(compile_fails_src("int main(void) { return _Generic(1, char: 2); }\n",
                            "no matching _Generic association"));
    CHECK(compile_fails_src("struct A { int x; };\n"
                            "int main(void){return __builtin_offsetof(struct A, y);}\n",
                            "unknown member in __builtin_offsetof"));
    CHECK(compile_fails_src("_Static_assert(0, \"bad\"); int main(void){return 0;}\n",
                            "static assertion failed"));
    CHECK(compile_fails_src("int main(void){ int x=1; _Static_assert(x, \"bad\"); return 0; }\n",
                            "static assertion requires constant expression"));
}

// ---------------------------------------------------------------------------
// Preprocessor
// ---------------------------------------------------------------------------

static const char *pp_include_cb(void *ctx, const char *name, int is_angle,
                                 size_t *len)
{
    (void)ctx;
    (void)is_angle;
    if (strcmp(name, "guard.h") == 0) {
        static const char s[] =
            "#ifndef GUARD_H\n"
            "#define GUARD_H\n"
            "#define GUARD_VAL 11\n"
            "#endif\n";
        *len = sizeof(s) - 1;
        return s;
    }
    if (strcmp(name, "once.h") == 0) {
        static const char s[] =
            "#pragma once\n"
            "int once_fn(void) { return 5; }\n";
        *len = sizeof(s) - 1;
        return s;
    }
    if (strcmp(name, "nested.h") == 0) {
        static const char s[] =
            "#include \"guard.h\"\n"
            "#define NESTED_VAL (GUARD_VAL + 1)\n";
        *len = sizeof(s) - 1;
        return s;
    }
    if (strcmp(name, "empty.h") == 0) {
        static const char s[] = "";
        *len = 0;
        return s;
    }
    if (strcmp(name, "rec.h") == 0) {
        static const char s[] = "#include \"rec.h\"\n";
        *len = sizeof(s) - 1;
        return s;
    }
    if (strcmp(name, "badcond.h") == 0) {
        static const char s[] = "#if 1\nint bad_fn(void) { return 0; }\n";
        *len = sizeof(s) - 1;
        return s;
    }
    return NULL;
}

static void test_tinycc_preprocessor(void)
{
    // Object/function/variadic macros, token paste/stringify, static asserts.
    CHECK_EQ_U(compile_ok_src(
        "#define N 10\n"
        "#define M (N + 5)\n"
        "#define ADD(a, b) ((a) + (b))\n"
        "#define VARIADIC(a, ...) (a + __VA_ARGS__)\n"
        "#define CAT(a, b) a ## b\n"
        "#define STR(x) #x\n"
        "_Static_assert(M == 15, \"\");\n"
        "_Static_assert(ADD(N, M) == 25, \"\");\n"
        "_Static_assert(VARIADIC(1, 2 + 3) == 6, \"\");\n"
        "int CAT(foo, bar) = 7;\n"
        "char *s = STR(hello);\n"
        "int main(void) { return foobar + s[0]; }\n"), 0);

    tinycc_result_t res;
    CHECK_EQ_U(tinycc_compile(
        "#define CAT(a, b) a ## b\n"
        "#define STR(x) #x\n"
        "int CAT(foo, bar) = 7;\n"
        "char *s = STR(hello);\n"
        "int main(void) { return foobar + s[0]; }\n", &res), 0);
    if (res.elf != NULL) {
        const tinycc_symbol_t *foobar = find_sym(&res, "foobar");
        CHECK(foobar != NULL);
        if (foobar != NULL) {
            CHECK_EQ_U(foobar->size, 4);
            size_t off = (size_t)(foobar->addr - res.data_addr);
            CHECK(off + 4 <= res.data_len);
            if (off + 4 <= res.data_len)
                CHECK_EQ_U(rd32(res.data + off), 7);
        }
        int found_hello = 0;
        for (size_t i = 0; i + 5 <= res.data_len; i++)
            if (memcmp(res.data + i, "hello", 5) == 0)
                found_hello = 1;
        CHECK(found_hello);
    }
    tinycc_result_free(&res);

    // Conditionals: #if/#ifdef/#ifndef/#elif/#else/#endif, defined(),
    // arithmetic and character constants.
    CHECK_EQ_U(compile_ok_src(
        "#define A 1\n"
        "#if defined(A) && (A == 1)\n"
        "#define V 10\n"
        "#elif 1\n"
        "#define V 20\n"
        "#else\n"
        "#define V 30\n"
        "#endif\n"
        "#if !defined(B) && ((1 << 2) == 4) && ('A' == 65)\n"
        "#define W 5\n"
        "#else\n"
        "#define W 6\n"
        "#endif\n"
        "#ifdef A\n"
        "#define X 1\n"
        "#endif\n"
        "#ifndef A\n"
        "#define X 99\n"
        "#endif\n"
        "#define Y 1\n"
        "#undef Y\n"
        "#ifdef Y\n"
        "#define Z 100\n"
        "#else\n"
        "#define Z 2\n"
        "#endif\n"
        "#if 0\n"
        "#error inactive error must be ignored\n"
        "#define V 999\n"
        "#endif\n"
        "_Static_assert(V == 10 && W == 5 && X == 1 && Z == 2, \"\");\n"
        "int main(void) { return V + W; }\n"), 0);

    // Backslash-newline continuation and #line / __LINE__.
    CHECK_EQ_U(tinycc_compile(
        "int line_val = __LINE__;\n"
        "#line 100\n"
        "int line_val2 = __LINE__;\n"
        "#define ADD2(a, b) \\\n"
        " ((a) + (b))\n"
        "_Static_assert(ADD2(2, 3) == 5, \"\");\n"
        "int main(void) { return 0; }\n", &res), 0);
    if (res.elf != NULL) {
        const tinycc_symbol_t *v1 = find_sym(&res, "line_val");
        const tinycc_symbol_t *v2 = find_sym(&res, "line_val2");
        CHECK(v1 != NULL && v2 != NULL);
        if (v1 != NULL && v2 != NULL) {
            CHECK_EQ_U(rd32(res.data + (v1->addr - res.data_addr)), 1);
            CHECK_EQ_U(rd32(res.data + (v2->addr - res.data_addr)), 100);
        }
    }
    tinycc_result_free(&res);

    // #warning is accepted and ignored.
    CHECK_EQ_U(compile_ok_src("#warning note\nint main(void){return 0;}\n"), 0);

    // Includes: guards, #pragma once, nested includes, macro include name,
    // empty file, and inactive missing include.
    CHECK_EQ_U(compile_ok_ex_src(
        "#include \"guard.h\"\n"
        "#include \"guard.h\"\n"
        "#include \"once.h\"\n"
        "#include \"once.h\"\n"
        "#include \"nested.h\"\n"
        "#include \"empty.h\"\n"
        "#define H \"guard.h\"\n"
        "#include H\n"
        "_Static_assert(GUARD_VAL == 11 && NESTED_VAL == 12, \"\");\n"
        "#if 0\n"
        "#include \"missing.h\"\n"
        "#endif\n"
        "int main(void) { return once_fn() + GUARD_VAL + NESTED_VAL; }\n",
        0x400000ULL, pp_include_cb), 0);

    CHECK(compile_fails_ex_src("#include \"missing.h\"\nint main(void){return 0;}\n",
                               pp_include_cb, "include file not found"));
    CHECK(compile_fails_ex_src("#include \"rec.h\"\nint main(void){return 0;}\n",
                               pp_include_cb, "include nesting too deep"));
    CHECK(compile_fails_ex_src("#include \"badcond.h\"\nint main(void){return 0;}\n",
                               pp_include_cb, "unterminated conditional in include"));
    CHECK(compile_fails_src("#include \"guard.h\"\nint main(void){return 0;}\n",
                            "include resolver not available"));
    CHECK(compile_fails_ex_src("#include foo\nint main(void){return 0;}\n",
                               pp_include_cb, "bad #include syntax"));
    CHECK(compile_fails_ex_src("#include \"abc\nint main(void){return 0;}\n",
                               pp_include_cb, "unterminated #include name"));

    // Preprocessor error paths.
    CHECK(compile_fails_src("#error boom\nint main(void){return 0;}\n",
                            "preprocessor #error"));
    CHECK(compile_fails_src("#foobar\nint main(void){return 0;}\n",
                            "unsupported preprocessor directive"));
    CHECK(compile_fails_src("#if 1\nint main(void){return 0;}\n",
                            "unterminated #if/#ifdef"));
    CHECK(compile_fails_src("#else\nint main(void){return 0;}\n",
                            "#else without #if"));
    CHECK(compile_fails_src("#elif 1\nint main(void){return 0;}\n",
                            "#elif without #if"));
    CHECK(compile_fails_src("#endif\nint main(void){return 0;}\n",
                            "#endif without #if"));
    CHECK(compile_fails_src("#define\nint main(void){return 0;}\n", "bad #define"));
    CHECK(compile_fails_src("#define F(a, b) ((a) + (b))\n"
                            "int main(void) { return F(1); }\n",
                            "wrong number of macro arguments"));
    CHECK(compile_fails_src("#define F(a, b, ...) a\n"
                            "int main(void) { return F(1); }\n",
                            "too few macro arguments"));
    CHECK(compile_fails_src("#define F(a) a\n"
                            "int main(void) { return F(1; }\n",
                            "unterminated macro invocation"));
    CHECK(compile_fails_src("#define A(x) x\n"
                            "int main(void) { return A(A(A(A(A(A(A(A(A(A(A(A(A(A(A(A(A(1))))))))))))))))); }\n",
                            "macro expansion too deep"));
    CHECK(compile_fails_src("#define N 4\n#undef N\n"
                            "int main(void) { return N; }\n",
                            "undefined global variable"));
}

// ---------------------------------------------------------------------------
// Microkernel C dialect: capabilities, __must_check, attributes and sections
// ---------------------------------------------------------------------------

static void test_tinycc_capabilities_and_attributes(void)
{
    // Capability handles: allowed operations and explicit casts.
    CHECK_EQ_U(compile_ok_src(
        "typedef __cap unsigned long cap_t;\n"
        "#define CAP_INVALID ((cap_t)0)\n"
        "cap_t g = (cap_t)1;\n"
        "cap_t pass(cap_t c) { return c; }\n"
        "int eq(cap_t a, cap_t b) { return a == b; }\n"
        "cap_t make(void) { return (cap_t)7; }\n"
        "int main(void) {\n"
        "  cap_t a = CAP_INVALID;\n"
        "  cap_t b = pass((cap_t)7);\n"
        "  cap_t c = a ? a : b;\n"
        "  cap_t *p = &b;\n"
        "  int ok = (a == CAP_INVALID) + (b != a) + (c == b);\n"
        "  ok += (a && b) + (!a) + eq(p[0], b) + (int)(b, c);\n"
        "  if (b) ok += 1;\n"
        "  ok += (int)__builtin_expect((int)(make() == b), 1);\n"
        "  return ok;\n"
        "}\n"), 0);

    // Capability rejection cases.
    CHECK(compile_fails_src(
        "typedef __cap unsigned long cap_t;\n"
        "int main(void) { cap_t c = 1; return (int)c; }\n",
        "initializer converts capability"));
    CHECK(compile_fails_src(
        "typedef __cap unsigned long cap_t;\n"
        "cap_t g = 1;\nint main(void){return 0;}\n",
        "global initializer converts capability"));
    CHECK(compile_fails_src(
        "typedef __cap unsigned long cap_t;\n"
        "cap_t g = {1};\nint main(void){return 0;}\n",
        "initializer converts capability"));
    CHECK(compile_fails_src(
        "typedef __cap unsigned long cap_t;\n"
        "int main(void) { cap_t a[1] = {1}; return 0; }\n",
        "initializer converts capability"));
    CHECK(compile_fails_src(
        "typedef __cap unsigned long cap_t;\n"
        "int main(void) { cap_t a=(cap_t)1; cap_t c = a ? a : 0; return 0; }\n",
        "conditional mixes capability"));
    CHECK(compile_fails_src(
        "typedef __cap unsigned long cap_t;\n"
        "int main(void) { cap_t a=(cap_t)1; return a == 0; }\n",
        "cannot compare capability with integer"));
    CHECK(compile_fails_src(
        "typedef __cap unsigned long cap_t;\n"
        "int main(void) { cap_t a=(cap_t)1,b=(cap_t)2; return a < b; }\n",
        "invalid operation on capability handle"));
    CHECK(compile_fails_src(
        "typedef __cap unsigned long cap_t;\n"
        "int main(void) { cap_t a=(cap_t)1; return (int)(a + a); }\n",
        "invalid operation on capability handle"));
    CHECK(compile_fails_src(
        "typedef __cap unsigned long cap_t;\n"
        "int main(void) { cap_t c = (cap_t)1; c++; return 0; }\n",
        "invalid ++/-- on capability handle"));
    CHECK(compile_fails_src(
        "typedef __cap unsigned long cap_t;\n"
        "int main(void) { cap_t c = (cap_t)1; return (int)(-c); }\n",
        "invalid unary - on capability handle"));
    CHECK(compile_fails_src(
        "typedef __cap unsigned long cap_t;\n"
        "int main(void) { cap_t c = (cap_t)1; return (int)(~c); }\n",
        "invalid unary ~ on capability handle"));
    CHECK(compile_fails_src(
        "typedef __cap unsigned long cap_t;\n"
        "int main(void) { cap_t c = (cap_t)1; c += (cap_t)1; return 0; }\n",
        "invalid compound assignment on capability handle"));
    CHECK(compile_fails_src(
        "typedef __cap unsigned long cap_t;\n"
        "int main(void) { cap_t a=(cap_t)1; void *p = &a; return p != 0; }\n",
        "initializer converts capability"));
    CHECK(compile_fails_src(
        "typedef __cap unsigned long cap_t;\n"
        "int f(cap_t c) { return (int)c; }\n"
        "int main(void) { return f(1); }\n",
        "argument passes capability"));
    CHECK(compile_fails_src(
        "typedef __cap unsigned long cap_t;\n"
        "cap_t f(void) { return; }\nint main(void){return 0;}\n",
        "capability-returning function must return a capability"));
    CHECK(compile_fails_src(
        "typedef __cap unsigned long cap_t;\n"
        "cap_t f(void) { return 1; }\nint main(void){return 0;}\n",
        "return converts capability"));
    CHECK(compile_fails_src(
        "typedef __cap unsigned long cap_t;\n"
        "int f(void) { return (cap_t)1; }\nint main(void){return 0;}\n",
        "return converts capability"));

    // __must_check / warn_unused_result.
    CHECK_EQ_U(compile_ok_src(
        "__attribute__((must_check)) int f(void) { return 1; }\n"
        "__must_check int g(void) { return 2; }\n"
        "int main(void) {\n"
        "  int x = f();\n"
        "  int y = g();\n"
        "  (void)f();\n"
        "  if (g()) x++;\n"
        "  return x + y + f();\n"
        "}\n"), 0);
    CHECK(compile_fails_src(
        "__attribute__((must_check)) int f(void) { return 1; }\n"
        "int main(void) { f(); return 0; }\n",
        "ignored return value of __must_check function"));
    CHECK(compile_fails_src(
        "__must_check int f(void) { return 1; }\n"
        "int main(void) { f(); return 0; }\n",
        "ignored return value of __must_check function"));
    CHECK(compile_fails_src(
        "__attribute__((warn_unused_result)) int f(void) { return 1; }\n"
        "int main(void) { f(); return 0; }\n",
        "ignored return value of __must_check function"));
    CHECK(compile_fails_src(
        "__attribute__((__warn_unused_result__)) int f(void) { return 1; }\n"
        "int main(void) { f(); return 0; }\n",
        "ignored return value of __must_check function"));
    CHECK(compile_fails_src(
        "__attribute__((must_check)) int f(void) { return 1; }\n"
        "int main(void) { 0, f(); return 0; }\n",
        "ignored return value of __must_check function"));
    CHECK(compile_fails_src(
        "__attribute__((must_check)) int f(void) { return 1; }\n"
        "int main(void) { f(), 0; return 0; }\n",
        "ignored return value of __must_check function"));

    tinycc_result_t res;
    CHECK_EQ_U(tinycc_compile(
        "__attribute__((must_check)) int mc_fn(void) { return 1; }\n"
        "int main(void) { int x = mc_fn(); return x; }\n", &res), 0);
    if (res.elf != NULL) {
        const tinycc_symbol_t *s = find_sym(&res, "mc_fn");
        CHECK(s != NULL && (s->flags & TINYCC_SYM_MUST_CHECK) != 0);
    }
    tinycc_result_free(&res);

    // Attributes: metadata flags, symbol properties, section headers.
    const char *attr_src =
        "__attribute__((weak)) int weak_fn(void) { return 1; }\n"
        "__attribute__((visibility(\"hidden\"))) int hidden_fn(void) { return 2; }\n"
        "__attribute__((visibility(\"internal\"))) int internal_fn(void) { return 3; }\n"
        "__attribute__((visibility(\"protected\"))) int protected_fn(void) { return 4; }\n"
        "__attribute__((section(\".custom_text\"), aligned(32))) int sec_fn(void) { return 5; }\n"
        "__attribute__((naked)) int naked_fn(void) { return 6; }\n"
        "__attribute__((interrupt)) int intr_fn(void) { return 7; }\n"
        "__attribute__((export(\"iface_export\"))) int exp_fn(void) { return 8; }\n"
        "__attribute__((export)) int exp_noname(void) { return 9; }\n"
        "__attribute__((entry)) int entry_fn(void) { return 10; }\n"
        "__attribute__((must_check)) int mc_fn(void) { return 11; }\n"
        "__attribute__((noreturn)) void nr_fn(void) { }\n"
        "__attribute__((unknown_attr(1, 2))) int unknown_fn(void) { return 12; }\n"
        "__declspec(foo) int declspec_g = 3;\n"
        "__attribute__((aligned(64))) long aligned_g = 9;\n"
        "__attribute__((aligned((4 * 1024)))) long big_aligned_g = 10;\n"
        "__attribute__((aligned(128))) int aligned_fn(void) { return 8; }\n"
        "__attribute__((section(\".custom_data\"), aligned(16))) long sec_g = 11;\n"
        "__attribute__((section(\".custom_bss\"))) long sec_bss;\n"
        "__attribute__((weak, visibility(\"protected\"), export(\"g_exp\"))) int weak_g = 13;\n"
        "_Alignas(32) int alignas_g;\n"
        "__naked int kw_naked(void) { return 14; }\n"
        "__weak int kw_weak(void) { return 15; }\n"
        "__must_check int kw_mc(void) { return 16; }\n"
        "__interrupt void kw_intr(void) { }\n"
        "int main(void) { return 0; }\n";
    CHECK_EQ_U(tinycc_compile(attr_src, &res), 0);
    if (res.elf != NULL) {
        const tinycc_symbol_t *s;
        s = find_sym(&res, "weak_fn");
        CHECK(s != NULL && s->binding == 1 && (s->flags & TINYCC_SYM_WEAK));
        s = find_sym(&res, "hidden_fn");
        CHECK(s != NULL && s->visibility == 2);
        s = find_sym(&res, "internal_fn");
        CHECK(s != NULL && s->visibility == 1);
        s = find_sym(&res, "protected_fn");
        CHECK(s != NULL && s->visibility == 3);
        s = find_sym(&res, "sec_fn");
        CHECK(s != NULL && strcmp(s->section, ".custom_text") == 0);
        CHECK(s != NULL && (s->addr % 32) == 0);
        s = find_sym(&res, "naked_fn");
        CHECK(s != NULL && (s->flags & TINYCC_SYM_NAKED));
        if (s != NULL) {
            size_t off = (size_t)(s->addr - res.text_addr);
            CHECK(off < res.text_len && res.text[off] != 0x55);
        }
        s = find_sym(&res, "intr_fn");
        CHECK(s != NULL && (s->flags & TINYCC_SYM_INTERRUPT));
        s = find_sym(&res, "exp_fn");
        CHECK(s != NULL && (s->flags & TINYCC_SYM_EXPORT) &&
              strcmp(s->export_name, "iface_export") == 0);
        s = find_sym(&res, "exp_noname");
        CHECK(s != NULL && (s->flags & TINYCC_SYM_EXPORT) &&
              s->export_name[0] == 0);
        s = find_sym(&res, "entry_fn");
        CHECK(s != NULL && (s->flags & TINYCC_SYM_ENTRY));
        CHECK(s != NULL && res.entry == s->addr);
        s = find_sym(&res, "mc_fn");
        CHECK(s != NULL && (s->flags & TINYCC_SYM_MUST_CHECK));
        s = find_sym(&res, "nr_fn");
        CHECK(s != NULL);
        s = find_sym(&res, "unknown_fn");
        CHECK(s != NULL);
        s = find_sym(&res, "declspec_g");
        CHECK(s != NULL && s->kind == 2 && s->size == 4);
        s = find_sym(&res, "aligned_g");
        CHECK(s != NULL && (s->addr % 64) == 0);
        s = find_sym(&res, "big_aligned_g");
        CHECK(s != NULL && (s->addr % 4096) == 0);
        s = find_sym(&res, "aligned_fn");
        CHECK(s != NULL && (s->addr % 128) == 0);
        s = find_sym(&res, "sec_g");
        CHECK(s != NULL && strcmp(s->section, ".custom_data") == 0 &&
              (s->addr % 16) == 0);
        s = find_sym(&res, "sec_bss");
        CHECK(s != NULL && strcmp(s->section, ".custom_bss") == 0);
        s = find_sym(&res, "weak_g");
        CHECK(s != NULL && s->binding == 1 && s->visibility == 3 &&
              (s->flags & TINYCC_SYM_WEAK) &&
              (s->flags & TINYCC_SYM_EXPORT) &&
              strcmp(s->export_name, "g_exp") == 0);
        s = find_sym(&res, "alignas_g");
        CHECK(s != NULL && (s->addr % 32) == 0);
        s = find_sym(&res, "kw_naked");
        CHECK(s != NULL && (s->flags & TINYCC_SYM_NAKED));
        s = find_sym(&res, "kw_weak");
        CHECK(s != NULL && s->binding == 1);
        s = find_sym(&res, "kw_mc");
        CHECK(s != NULL && (s->flags & TINYCC_SYM_MUST_CHECK));
        s = find_sym(&res, "kw_intr");
        CHECK(s != NULL && (s->flags & TINYCC_SYM_INTERRUPT));

        // Section headers: types, flags and W^X, plus symbol containment.
        const uint8_t *sh;
        // Custom sections split .text/.data/.bss, so standard section sizes
        // are <= the aggregate text/data/bss lengths.
        sh = elf_find_section(&res, ".text");
        CHECK(sh != NULL);
        if (sh) {
            CHECK_EQ_U(rd32(sh + 4), 1); // SHT_PROGBITS
            CHECK_EQ_U(rd32(sh + 8) & 7, 6); // ALLOC|EXEC
            CHECK_EQ_U(rd64(sh + 16), res.text_addr);
            CHECK(rd64(sh + 32) > 0 && rd64(sh + 32) <= res.text_len);
        }
        sh = elf_find_section(&res, ".data");
        CHECK(sh != NULL);
        if (sh) {
            CHECK_EQ_U(rd32(sh + 4), 1);
            CHECK_EQ_U(rd32(sh + 8) & 7, 3); // ALLOC|WRITE
            CHECK_EQ_U(rd64(sh + 16), res.data_addr);
            CHECK(rd64(sh + 32) > 0 && rd64(sh + 32) <= res.data_len);
        }
        sh = elf_find_section(&res, ".bss");
        CHECK(sh != NULL);
        if (sh) {
            CHECK_EQ_U(rd32(sh + 4), 8); // SHT_NOBITS
            CHECK_EQ_U(rd32(sh + 8) & 7, 3);
            CHECK_EQ_U(rd64(sh + 16), res.bss_addr);
            CHECK(rd64(sh + 32) > 0 && rd64(sh + 32) <= res.bss_len);
        }
        sh = elf_find_section(&res, ".custom_text");
        CHECK(sh != NULL);
        if (sh) {
            CHECK_EQ_U(rd32(sh + 4), 1);
            CHECK_EQ_U(rd32(sh + 8) & 7, 6);
            CHECK(rd64(sh + 48) >= 32);
            const tinycc_symbol_t *sf = find_sym(&res, "sec_fn");
            if (sf) {
                uint64_t a = rd64(sh + 16), sz = rd64(sh + 32);
                CHECK(sf->addr >= a && sf->addr < a + sz);
            }
        }
        sh = elf_find_section(&res, ".custom_data");
        CHECK(sh != NULL);
        if (sh) {
            CHECK_EQ_U(rd32(sh + 4), 1);
            CHECK_EQ_U(rd32(sh + 8) & 7, 3);
            const tinycc_symbol_t *sg = find_sym(&res, "sec_g");
            if (sg) {
                uint64_t a = rd64(sh + 16), sz = rd64(sh + 32);
                CHECK(sg->addr >= a && sg->addr < a + sz);
            }
        }
        sh = elf_find_section(&res, ".custom_bss");
        CHECK(sh != NULL);
        if (sh) {
            CHECK_EQ_U(rd32(sh + 4), 8);
            CHECK_EQ_U(rd32(sh + 8) & 7, 3);
            const tinycc_symbol_t *sb = find_sym(&res, "sec_bss");
            if (sb) {
                uint64_t a = rd64(sh + 16), sz = rd64(sh + 32);
                CHECK(sb->addr >= a && sb->addr < a + sz);
            }
        }
        uint64_t shoff = rd64(res.elf + 40);
        int shnum = rd16(res.elf + 60);
        int w_x_violation = 0;
        for (int i = 1; i < shnum; i++) {
            const uint8_t *h = res.elf + shoff + (uint64_t)i * 64;
            uint64_t flags = rd64(h + 8);
            if ((flags & 1) && (flags & 4))
                w_x_violation = 1;
        }
        CHECK_EQ_U(w_x_violation, 0);
    }
    tinycc_result_free(&res);

    // Mixed initialized/uninitialized custom section becomes PROGBITS data.
    CHECK_EQ_U(tinycc_compile(
        "__attribute__((section(\".mix\"))) int mix_a = 1;\n"
        "__attribute__((section(\".mix\"))) int mix_b;\n"
        "int main(void) { return mix_a + mix_b; }\n", &res), 0);
    if (res.elf != NULL) {
        const uint8_t *sh = elf_find_section(&res, ".mix");
        CHECK(sh != NULL);
        if (sh) {
            CHECK_EQ_U(rd32(sh + 4), 1);
            CHECK_EQ_U(rd32(sh + 8) & 7, 3);
        }
        const tinycc_symbol_t *mb = find_sym(&res, "mix_b");
        CHECK(mb != NULL && mb->addr >= res.data_addr &&
              mb->addr < res.data_addr + res.data_len);
    }
    tinycc_result_free(&res);

    // Packed struct layout.
    CHECK_EQ_U(compile_ok_src(
        "struct __attribute__((packed)) P { char c; int i; short s; };\n"
        "struct Q { char c; int i; } __attribute__((packed));\n"
        "_Static_assert(sizeof(struct P) == 7, \"\");\n"
        "_Static_assert(sizeof(struct Q) == 5, \"\");\n"
        "_Static_assert(__builtin_offsetof(struct P, i) == 1, \"\");\n"
        "_Static_assert(__builtin_offsetof(struct Q, i) == 1, \"\");\n"
        "int main(void) { return 0; }\n"), 0);

    // Attribute error paths.
    CHECK(compile_fails_src("__attribute__((aligned(3))) int g;\n"
                            "int main(void){return 0;}\n",
                            "aligned argument must be a positive power of two"));
    CHECK(compile_fails_src("__attribute__((aligned(0))) int g;\n"
                            "int main(void){return 0;}\n",
                            "aligned argument must be a positive power of two"));
    CHECK(compile_fails_src("__attribute__((aligned(-4))) int g;\n"
                            "int main(void){return 0;}\n",
                            "aligned argument must be a positive power of two"));
    CHECK(compile_fails_src("int main(void){ _Alignas(3) int x; return x; }\n",
                            "_Alignas argument must be a positive power of two"));
    CHECK(compile_fails_src("int main(void){ _Alignas(0) int x; return x; }\n",
                            "_Alignas argument must be a positive power of two"));
    CHECK(compile_fails_src("__attribute__((naked)) int f(void){ int x=1; return x; }\n"
                            "int main(void){return 0;}\n",
                            "naked function cannot have parameters or locals"));
    CHECK(compile_fails_src("__attribute__((naked)) int f(int x){ return x; }\n"
                            "int main(void){return 0;}\n",
                            "naked function cannot have parameters or locals"));
    CHECK(compile_fails_src("int g(void){return 1;}\n"
                            "__attribute__((naked)) int f(void){ return g(); }\n"
                            "int main(void){return 0;}\n",
                            "naked function cannot call other functions"));
    CHECK(compile_fails_src("__attribute__((interrupt)) int f(int x){return x;}\n"
                            "int main(void){return 0;}\n",
                            "interrupt handler cannot take parameters"));
    // section(".text") on a function is just the default section.
    CHECK_EQ_U(compile_ok_src(
        "__attribute__((section(\".text\"))) int f(void){return 1;}\n"
        "int main(void){return 0;}\n"), 0);
    CHECK(compile_fails_src("__attribute__((section(\".data\"))) int f(void){return 1;}\n"
                            "int main(void){return 0;}\n",
                            "custom section name collides with a standard section"));
    CHECK(compile_fails_src("__attribute__((section(\".text\"))) int g = 1;\n"
                            "int main(void){return 0;}\n",
                            "custom section name collides with a standard section"));
    CHECK(compile_fails_src("__attribute__((section(\".bss\"))) int g = 1;\n"
                            "int main(void){return 0;}\n",
                            "initialized object cannot be placed in .bss"));
    CHECK(compile_fails_src("__attribute__((section(\".same\"))) int f(void){return 1;}\n"
                            "__attribute__((section(\".same\"))) int g = 2;\n"
                            "int main(void){return 0;}\n",
                            "duplicate custom section name"));

    // Too many distinct custom function sections (max 16 total incl. .text).
    char toomany[4096];
    size_t pos = 0;
    for (int i = 0; i < 16; i++) {
        pos += (size_t)snprintf(toomany + pos, sizeof(toomany) - pos,
                                "__attribute__((section(\".f%d\"))) int f%d(void){return %d;}\n",
                                i, i, i);
    }
    pos += (size_t)snprintf(toomany + pos, sizeof(toomany) - pos,
                            "int main(void){return 0;}\n");
    CHECK(compile_fails_src(toomany, "too many function sections"));
}

// ---------------------------------------------------------------------------
// Address spaces, per-core/TLS, atomics and MMIO intrinsics
// ---------------------------------------------------------------------------

static void test_tinycc_address_spaces_and_intrinsics(void)
{
    // Address-space qualifier acceptance and rejection.
    CHECK_EQ_U(compile_ok_src(
        "int g(__user void *q) { (void)q; return 0; }\n"
        "int f(__user int *p) {\n"
        "  __user int *q = p;\n"
        "  int nz = (p != 0);\n"
        "  __user int *r = p + 1;\n"
        "  (void)r;\n"
        "  return nz + g((__user void *)q) + (int)__builtin_addrspace_raw(q);\n"
        "}\n"
        "int main(void) { return 0; }\n"), 0);
    CHECK_EQ_U(compile_ok_src(
        "int f(__kernel int *p, __shared int *q, __dma int *r, __mmio int *m) {\n"
        "  __kernel int *p2 = p; __shared int *q2 = q;\n"
        "  __dma int *r2 = r; __mmio int *m2 = m;\n"
        "  return *p2 + *q2 + *r2 + *m2\n"
        "       + (int)(__builtin_addrspace_raw(p) + __builtin_addrspace_raw(q)\n"
        "             + __builtin_addrspace_raw(r) + __builtin_addrspace_raw(m));\n"
        "}\n"
        "int main(void) { return 0; }\n"), 0);
    CHECK_EQ_U(compile_ok_src(
        "int f(void) { __user int *p = (__user int *)0x1000; return p != 0; }\n"
        "int main(void) { return 0; }\n"), 0);
    CHECK_EQ_U(compile_ok_src(
        "__attribute__((address_space(1))) int *gp;\n"
        "int f(void) { return (int)__builtin_addrspace_raw(gp); }\n"
        "int main(void) { return 0; }\n"), 0);

    // __user pointer dereference is always rejected.
    CHECK(compile_fails_src("int f(__user int *p) { return *p; }\n"
                            "int main(void){return 0;}\n",
                            "cannot dereference __user pointer directly"));
    CHECK(compile_fails_src("int f(__user int *p) { return p[0]; }\n"
                            "int main(void){return 0;}\n",
                            "cannot dereference __user pointer directly"));
    CHECK(compile_fails_src("int f(__user int *p) { *(p + 1) = 1; return 0; }\n"
                            "int main(void){return 0;}\n",
                            "cannot dereference __user pointer directly"));
    CHECK(compile_fails_src("struct S { int x; };\n"
                            "int f(__user struct S *p) { return p->x; }\n"
                            "int main(void){return 0;}\n",
                            "cannot dereference __user pointer directly"));
    CHECK(compile_fails_src("int f(__user int *p) { *p += 1; return 0; }\n"
                            "int main(void){return 0;}\n",
                            "cannot dereference __user pointer directly"));
    CHECK(compile_fails_src("__attribute__((address_space(1))) int *p;\n"
                            "int f(void) { return *p; }\n"
                            "int main(void){return 0;}\n",
                            "cannot dereference __user pointer directly"));

    // Explicit casts/assignments/arguments cannot silently cross address spaces.
    CHECK(compile_fails_src("int f(__user int *p) { int *q = p; return *q; }\n"
                            "int main(void){return 0;}\n",
                            "implicit conversion between address spaces"));
    CHECK(compile_fails_src("int f(__user int *p) { int *q = (int *)p; return *q; }\n"
                            "int main(void){return 0;}\n",
                            "invalid cast from address-space pointer"));
    CHECK(compile_fails_src("int f(int *q) { __user int *p = (__user int *)q; return 0; }\n"
                            "int main(void){return 0;}\n",
                            "invalid cast to address-space pointer"));
    CHECK(compile_fails_src("int f(__user int *p) { return (int)(long)p; }\n"
                            "int main(void){return 0;}\n",
                            "invalid cast from address-space pointer"));
    CHECK(compile_fails_src("int f(int *q) { __user int *p = q; return 0; }\n"
                            "int main(void){return 0;}\n",
                            "implicit conversion between address spaces"));
    CHECK(compile_fails_src("int g(int *q) { return *q; }\n"
                            "int f(__user int *p) { return g(p); }\n"
                            "int main(void){return 0;}\n",
                            "implicit conversion between address spaces"));
    CHECK(compile_fails_src("int g(__user int *p) { return (int)__builtin_addrspace_raw(p); }\n"
                            "int f(int *q) { return g(q); }\n"
                            "int main(void){return 0;}\n",
                            "implicit conversion between address spaces"));
    CHECK(compile_fails_src("int f(__kernel int *p) { __shared int *q = p; return *q; }\n"
                            "int main(void){return 0;}\n",
                            "implicit conversion between address spaces"));
    CHECK(compile_fails_src("int f(__kernel int *p) { __shared int *q = (__shared int *)p; return *q; }\n"
                            "int main(void){return 0;}\n",
                            "invalid cast from address-space pointer"));
    CHECK(compile_fails_src("int f(__kernel int *p) { int *q = (int *)p; return *q; }\n"
                            "int main(void){return 0;}\n",
                            "invalid cast from address-space pointer"));
    CHECK(compile_fails_src("int f(int *q) { __kernel int *p = (__kernel int *)q; return *p; }\n"
                            "int main(void){return 0;}\n",
                            "invalid cast to address-space pointer"));
    CHECK(compile_fails_src("int g(__shared int *p) { return *p; }\n"
                            "int f(__kernel int *p) { return g(p); }\n"
                            "int main(void){return 0;}\n",
                            "implicit conversion between address spaces"));
    CHECK(compile_fails_src("int f(__user int *p) { return (int)__builtin_addrspace_raw(); }\n"
                            "int main(void){return 0;}\n",
                            "wrong number of intrinsic arguments"));
    CHECK(compile_fails_src("int f(__user int *p) { return (int)__builtin_addrspace_raw(p, p); }\n"
                            "int main(void){return 0;}\n",
                            "wrong number of intrinsic arguments"));

    // MMIO intrinsics compile for all widths and reject wrong arities.
    CHECK_EQ_U(compile_ok_src(
        "unsigned long g64; unsigned int g32; unsigned short g16; unsigned char g8;\n"
        "int main(void) {\n"
        "  __builtin_mmio_write64(&g64, 0x1122334455667788L);\n"
        "  long v64 = __builtin_mmio_read64(&g64);\n"
        "  __builtin_mmio_write32(&g32, 0xDEADBEEFu);\n"
        "  unsigned int v32 = __builtin_mmio_read32(&g32);\n"
        "  __builtin_mmio_write16(&g16, 0xBEEF);\n"
        "  unsigned int v16 = __builtin_mmio_read16(&g16);\n"
        "  __builtin_mmio_write8(&g8, 0xA5);\n"
        "  unsigned int v8 = __builtin_mmio_read8(&g8);\n"
        "  return (int)(v64 + v32 + v16 + v8);\n"
        "}\n"), 0);
    CHECK_EQ_U(compile_ok_src(
        "int f(__mmio unsigned int *p) {\n"
        "  __builtin_mmio_write32(p, 1);\n"
        "  return (int)__builtin_mmio_read32(p);\n"
        "}\nint main(void){return 0;}\n"), 0);
    CHECK(compile_fails_src("int f(__mmio unsigned int *p) { __builtin_mmio_write32(p); return 0; }\n"
                            "int main(void){return 0;}\n",
                            "wrong number of intrinsic arguments"));
    CHECK(compile_fails_src("int f(void) { return (int)__builtin_mmio_read8(1, 2); }\n"
                            "int main(void){return 0;}\n",
                            "wrong number of intrinsic arguments"));
    CHECK(compile_fails_src("int f(void) { __builtin_mmio_write64(1); return 0; }\n"
                            "int main(void){return 0;}\n",
                            "wrong number of intrinsic arguments"));

    // Per-core/TLS aliases, alignment, offsets and metadata.
    tinycc_result_t res;
    const char *pc_src =
        "__percore char a;\n"
        "__percore long b;\n"
        "__thread int c;\n"
        "_Thread_local long d;\n"
        "__seg_gs char e;\n"
        "__percore long arr[4];\n"
        "__percore long z = 0;\n"
        "long read_gs(__percore long *p) { return *p; }\n"
        "long rmw_gs(__percore long *p) { return __atomic_fetch_add(p, 1, __ATOMIC_SEQ_CST); }\n"
        "int main(void) { return 0; }\n";
    CHECK_EQ_U(tinycc_compile(pc_src, &res), 0);
    if (res.elf != NULL) {
        CHECK_EQ_U(res.percore_len, 80);
        const char *names[] = {"a", "b", "c", "d", "e", "arr", "z"};
        uint64_t offs[] = {0, 8, 16, 24, 32, 40, 72};
        for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
            const tinycc_symbol_t *s = find_sym(&res, names[i]);
            CHECK(s != NULL);
            if (s != NULL) {
                CHECK_EQ_U(s->addr, offs[i]);
                CHECK_EQ_U(s->flags & TINYCC_SYM_PERCORE, TINYCC_SYM_PERCORE);
                CHECK(strcmp(s->section, ".percore") == 0);
            }
        }
        const tinycc_symbol_t *arr = find_sym(&res, "arr");
        CHECK(arr != NULL && arr->size == 32);
        static const uint8_t gs_load[] = {0x65, 0x48, 0x8b, 0x00};
        static const uint8_t gs_cmpxchg[] = {0x65, 0xf0, 0x48, 0x0f, 0xb1, 0x17};
        CHECK(has_bytes(res.text, res.text_len, gs_load, sizeof(gs_load)));
        CHECK(has_bytes(res.text, res.text_len, gs_cmpxchg, sizeof(gs_cmpxchg)));
    }
    tinycc_result_free(&res);

    // Static local per-core storage is promoted to a mangled per-core global.
    CHECK_EQ_U(tinycc_compile(
        "int f(void) { static __percore long x; return 0; }\n"
        "int main(void) { return f(); }\n", &res), 0);
    if (res.elf != NULL) {
        const tinycc_symbol_t *s = find_sym(&res, "static_0_x");
        CHECK(s != NULL && (s->flags & TINYCC_SYM_PERCORE) != 0 &&
              strcmp(s->section, ".percore") == 0);
        CHECK_EQ_U(res.percore_len, 8);
    }
    tinycc_result_free(&res);

    // Per-core rejection cases.
    CHECK(compile_fails_src("__percore long a = 1; int main(void){return 0;}\n",
                            "per-core global initializer must be zero"));
    CHECK(compile_fails_src("int f(void) { __percore long a; return 0; }\n"
                            "int main(void){return 0;}\n",
                            "per-core storage must be at file scope or static"));

    // Atomic/sync/fence intrinsics compile and emit the expected primitives.
    CHECK_EQ_U(tinycc_compile(
        "long ga; int gi; unsigned char gc; unsigned short gs;\n"
        "long f(long *p, long v) {\n"
        "  __atomic_store_n(p, v, __ATOMIC_RELEASE);\n"
        "  long a = __atomic_load_n(p, __ATOMIC_ACQUIRE);\n"
        "  long b = __atomic_fetch_add(p, 1, __ATOMIC_SEQ_CST);\n"
        "  long c = __atomic_fetch_sub(p, 1, __ATOMIC_SEQ_CST);\n"
        "  long d = __atomic_add_fetch(p, 2, __ATOMIC_ACQ_REL);\n"
        "  long e = __atomic_sub_fetch(p, 2, __ATOMIC_ACQ_REL);\n"
        "  long g = __atomic_fetch_and(p, 3, __ATOMIC_SEQ_CST);\n"
        "  long h = __atomic_fetch_or(p, 4, __ATOMIC_SEQ_CST);\n"
        "  long i = __atomic_fetch_xor(p, 5, __ATOMIC_SEQ_CST);\n"
        "  long j = __atomic_exchange_n(p, 6, __ATOMIC_SEQ_CST);\n"
        "  long exp = 6;\n"
        "  int ok = __atomic_compare_exchange_n(p, &exp, 7, 0,\n"
        "                                       __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);\n"
        "  int cb = __sync_bool_compare_and_swap(p, 7, 8);\n"
        "  long cv = __sync_val_compare_and_swap(p, 8, 9);\n"
        "  __sync_lock_test_and_set(&gi, 1);\n"
        "  __sync_lock_release(&gi);\n"
        "  __sync_synchronize();\n"
        "  __atomic_thread_fence(__ATOMIC_SEQ_CST);\n"
        "  __atomic_signal_fence(__ATOMIC_SEQ_CST);\n"
        "  __barrier();\n"
        "  __builtin_barrier();\n"
        "  return a + b + c + d + e + g + h + i + j + ok + cb + cv;\n"
        "}\n"
        "int main(void) { return (int)f(&ga, 1); }\n", &res), 0);
    if (res.elf != NULL) {
        static const uint8_t lock_cmpxchg[] = {0xf0, 0x48, 0x0f, 0xb1, 0x17};
        static const uint8_t mfence[] = {0x0f, 0xae, 0xf0};
        CHECK(has_bytes(res.text, res.text_len, lock_cmpxchg,
                        sizeof(lock_cmpxchg)));
        CHECK(has_bytes(res.text, res.text_len, mfence, sizeof(mfence)));
    }
    tinycc_result_free(&res);

    // Fence orderings, popcnt and I/O/MSR intrinsics compile.
    CHECK_EQ_U(tinycc_compile(
        "void fences(void) {\n"
        "  __atomic_thread_fence(__ATOMIC_RELAXED);\n"
        "  __atomic_thread_fence(__ATOMIC_ACQUIRE);\n"
        "  __atomic_thread_fence(__ATOMIC_RELEASE);\n"
        "  __atomic_thread_fence(__ATOMIC_SEQ_CST);\n"
        "}\n"
        "int f(long x, unsigned int y) {\n"
        "  return __builtin_popcnt64(x) + __builtin_popcnt32(y);\n"
        "}\n"
        "long msr(unsigned int m, long v) {\n"
        "  __builtin_wrmsr(m, v);\n"
        "  return __builtin_rdmsr(m);\n"
        "}\n"
        "void io(unsigned short port, unsigned char v) {\n"
        "  __builtin_outb(port, v); __builtin_outw(port, v); __builtin_outl(port, v);\n"
        "  (void)__builtin_inb(port); (void)__builtin_inw(port); (void)__builtin_inl(port);\n"
        "  (void)__builtin_cli(); __builtin_sti(1); __builtin_pause();\n"
        "}\n"
        "int main(void) { return 0; }\n", &res), 0);
    if (res.elf != NULL) {
        static const uint8_t lfence[] = {0x0f, 0xae, 0xe8};
        static const uint8_t sfence[] = {0x0f, 0xae, 0xf8};
        static const uint8_t popcnt64[] = {0xf3, 0x48, 0x0f, 0xb8, 0xc7};
        static const uint8_t popcnt32[] = {0xf3, 0x0f, 0xb8, 0xc7};
        static const uint8_t wrmsr[] = {0x0f, 0x30};
        static const uint8_t rdmsr[] = {0x0f, 0x32};
        static const uint8_t pause[] = {0xf3, 0x90};
        CHECK(has_bytes(res.text, res.text_len, lfence, sizeof(lfence)));
        CHECK(has_bytes(res.text, res.text_len, sfence, sizeof(sfence)));
        CHECK(has_bytes(res.text, res.text_len, popcnt64, sizeof(popcnt64)));
        CHECK(has_bytes(res.text, res.text_len, popcnt32, sizeof(popcnt32)));
        CHECK(has_bytes(res.text, res.text_len, wrmsr, sizeof(wrmsr)));
        CHECK(has_bytes(res.text, res.text_len, rdmsr, sizeof(rdmsr)));
        CHECK(has_bytes(res.text, res.text_len, pause, sizeof(pause)));
    }
    tinycc_result_free(&res);

    // Intrinsic arity errors.
    CHECK(compile_fails_src("long g; int f(void){ return (int)__atomic_load_n(&g); }\n"
                            "int main(void){return 0;}\n",
                            "wrong number of intrinsic arguments"));
    CHECK(compile_fails_src("long g; void f(void){ __atomic_store_n(&g, 1); }\n"
                            "int main(void){return 0;}\n",
                            "wrong number of intrinsic arguments"));
    CHECK(compile_fails_src("long g; long f(void){ return __atomic_fetch_add(&g, 1); }\n"
                            "int main(void){return 0;}\n",
                            "wrong number of intrinsic arguments"));
    CHECK(compile_fails_src("long g; int f(void){ long e=0; return __atomic_compare_exchange_n(&g,&e,1,0,5); }\n"
                            "int main(void){return 0;}\n",
                            "wrong number of intrinsic arguments"));
    CHECK(compile_fails_src("int g; int f(void){ return __sync_bool_compare_and_swap(&g, 0); }\n"
                            "int main(void){return 0;}\n",
                            "wrong number of intrinsic arguments"));
    CHECK(compile_fails_src("int g; int f(void){ return __sync_lock_test_and_set(&g); }\n"
                            "int main(void){return 0;}\n",
                            "wrong number of intrinsic arguments"));
    CHECK(compile_fails_src("int g; void f(void){ __sync_lock_release(&g, 1); }\n"
                            "int main(void){return 0;}\n",
                            "wrong number of intrinsic arguments"));
    CHECK(compile_fails_src("void f(void){ __barrier(1); }\n"
                            "int main(void){return 0;}\n",
                            "wrong number of intrinsic arguments"));
    CHECK(compile_fails_src("int f(void){ return __builtin_outb(1, 2, 3); }\n"
                            "int main(void){return 0;}\n",
                            "wrong number of intrinsic arguments"));
}

// ---------------------------------------------------------------------------
// Functions / ABI / globals / strings / initializers
// ---------------------------------------------------------------------------

static void test_tinycc_functions_and_abi(void)
{
    // Recursion and mutual recursion.
    CHECK_EQ_U(compile_ok_src(
        "int fib(int n) { if (n < 2) return n; return fib(n - 1) + fib(n - 2); }\n"
        "int is_odd(int n);\n"
        "int is_even(int n) { return n == 0 ? 1 : is_odd(n - 1); }\n"
        "int is_odd(int n) { return n == 0 ? 0 : is_even(n - 1); }\n"
        "int main(void) { return fib(10) + is_even(6); }\n"), 0);

    // Many arguments: >6 uses stack slots; 16 args is the supported maximum.
    tinycc_result_t res;
    CHECK_EQ_U(tinycc_compile(
        "int sum16(int a,int b,int c,int d,int e,int f,int g,int h,\n"
        "          int i,int j,int k,int l,int m,int n,int o,int p) {\n"
        "  return a+b+c+d+e+f+g+h+i+j+k+l+m+n+o+p;\n"
        "}\n"
        "typedef int (*sum16_fn)(int,int,int,int,int,int,int,int,\n"
        "                        int,int,int,int,int,int,int,int);\n"
        "int main(void) {\n"
        "  sum16_fn fp = sum16;\n"
        "  return sum16(1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16)\n"
        "       + fp(1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1);\n"
        "}\n", &res), 0);
    if (res.elf != NULL) {
        static const uint8_t stack_arg0[] = {0x48, 0x8b, 0x85, 0x10, 0x00, 0x00, 0x00};
        static const uint8_t stack_arg9[] = {0x48, 0x8b, 0x85, 0x58, 0x00, 0x00, 0x00};
        static const uint8_t cleanup16[] = {0x48, 0x83, 0xc4, 0x50}; // 10*8
        CHECK(has_bytes(res.text, res.text_len, stack_arg0, sizeof(stack_arg0)));
        CHECK(has_bytes(res.text, res.text_len, stack_arg9, sizeof(stack_arg9)));
        CHECK(has_bytes(res.text, res.text_len, cleanup16, sizeof(cleanup16)));
    }
    tinycc_result_free(&res);

    CHECK(compile_fails_src(
        "int f(int a,int b,int c,int d,int e,int f,int g,int h,\n"
        "      int i,int j,int k,int l,int m,int n,int o,int p,int q) {\n"
        "  return 0;\n"
        "}\nint main(void){return 0;}\n",
        "too many parameters"));
    CHECK(compile_fails_src(
        "int f(int a){return a;}\n"
        "int main(void) { return f(1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17); }\n",
        "too many arguments"));

    // Struct values: copies/assignments work; by-value args and returns are
    // rejected cleanly (see TODO note at end of this file).
    CHECK_EQ_U(compile_ok_src(
        "struct S { int a; int b; };\n"
        "struct S g = { .b = 2, .a = 1 };\n"
        "int main(void) {\n"
        "  struct S a = {1, 2};\n"
        "  struct S b = a;\n"
        "  struct S c;\n"
        "  c = b;\n"
        "  c.a = 3;\n"
        "  return c.a + c.b + g.a + g.b;\n"
        "}\n"), 0);
    CHECK(compile_fails_src(
        "struct S { int a; };\n"
        "int f(struct S s) { return s.a; }\n"
        "int main(void) { struct S s = {1}; return f(s); }\n",
        "struct value unsupported"));
    CHECK(compile_fails_src(
        "struct S { int a; };\n"
        "struct S f(void) { struct S s = {1}; return s; }\n"
        "int main(void) { return 0; }\n",
        "struct value unsupported"));
    CHECK(compile_fails_src(
        "struct S { int a; };\n"
        "struct S a; struct S b = a;\n"
        "int main(void) { return 0; }\n",
        "struct global initializer unsupported"));

    // Signed/unsigned conversions emit proper extension/truncation opcodes.
    CHECK_EQ_U(tinycc_compile(
        "int s8(long x) { return (signed char)x; }\n"
        "unsigned int u8(long x) { return (unsigned char)x; }\n"
        "int s16(long x) { return (short)x; }\n"
        "unsigned int u16(long x) { return (unsigned short)x; }\n"
        "int s32(unsigned int x) { return (int)x; }\n"
        "unsigned int u32(int x) { return (unsigned int)x; }\n"
        "int main(void) { return s8(1)+u8(2)+s16(3)+u16(4)+s32(5)+u32(6); }\n",
        &res), 0);
    if (res.elf != NULL) {
        static const uint8_t sx8[] = {0x48, 0x0f, 0xbe, 0xc0};
        static const uint8_t zx8[] = {0x48, 0x0f, 0xb6, 0xc0};
        static const uint8_t sx16[] = {0x48, 0x0f, 0xbf, 0xc0};
        static const uint8_t zx16[] = {0x48, 0x0f, 0xb7, 0xc0};
        static const uint8_t sx32[] = {0x48, 0x63, 0xc0};
        static const uint8_t zx32[] = {0x89, 0xc0};
        CHECK(has_bytes(res.text, res.text_len, sx8, sizeof(sx8)));
        CHECK(has_bytes(res.text, res.text_len, zx8, sizeof(zx8)));
        CHECK(has_bytes(res.text, res.text_len, sx16, sizeof(sx16)));
        CHECK(has_bytes(res.text, res.text_len, zx16, sizeof(zx16)));
        CHECK(has_bytes(res.text, res.text_len, sx32, sizeof(sx32)));
        CHECK(has_bytes(res.text, res.text_len, zx32, sizeof(zx32)));
    }
    tinycc_result_free(&res);

    // Signed/unsigned division and modulo opcodes, including negatives in
    // constant expressions.
    CHECK_EQ_U(compile_ok_src(
        "_Static_assert(-7 / 2 == -3, \"\");\n"
        "_Static_assert(-7 % 2 == -1, \"\");\n"
        "_Static_assert(7 % -2 == 1, \"\");\n"
        "int sdiv(int a, int b) { return a / b; }\n"
        "int smod(int a, int b) { return a % b; }\n"
        "unsigned int udiv(unsigned int a, unsigned int b) { return a / b; }\n"
        "unsigned int umod(unsigned int a, unsigned int b) { return a % b; }\n"
        "int main(void) { return sdiv(-7,2)+smod(-7,2)+(int)udiv(9u,2u)+(int)umod(9u,2u); }\n"),
        0);
    CHECK_EQ_U(tinycc_compile(
        "int sdiv(int a, int b) { return a / b; }\n"
        "int smod(int a, int b) { return a % b; }\n"
        "unsigned int udiv(unsigned int a, unsigned int b) { return a / b; }\n"
        "unsigned int umod(unsigned int a, unsigned int b) { return a % b; }\n"
        "int main(void) { return 0; }\n", &res), 0);
    if (res.elf != NULL) {
        static const uint8_t cqo[] = {0x48, 0x99};
        static const uint8_t idiv[] = {0x48, 0xf7, 0xf9};
        static const uint8_t xor_edx[] = {0x31, 0xd2};
        static const uint8_t udiv_op[] = {0x48, 0xf7, 0xf1};
        static const uint8_t rdx_to_rax[] = {0x48, 0x89, 0xd0};
        CHECK(has_bytes(res.text, res.text_len, cqo, sizeof(cqo)));
        CHECK(has_bytes(res.text, res.text_len, idiv, sizeof(idiv)));
        CHECK(has_bytes(res.text, res.text_len, xor_edx, sizeof(xor_edx)));
        CHECK(has_bytes(res.text, res.text_len, udiv_op, sizeof(udiv_op)));
        CHECK(has_bytes(res.text, res.text_len, rdx_to_rax, sizeof(rdx_to_rax)));
    }
    tinycc_result_free(&res);

    // Shift opcodes: signed right shift is arithmetic, unsigned is logical.
    CHECK_EQ_U(tinycc_compile(
        "int sar_fn(int a, int b) { return a >> b; }\n"
        "unsigned int shr_fn(unsigned int a, unsigned int b) { return a >> b; }\n"
        "int shl_fn(int a, int b) { return a << b; }\n"
        "int main(void) { return 0; }\n", &res), 0);
    if (res.elf != NULL) {
        static const uint8_t sar_op[] = {0x48, 0xd3, 0xf8};
        static const uint8_t shr_op[] = {0x48, 0xd3, 0xe8};
        static const uint8_t shl_op[] = {0x48, 0xd3, 0xe0};
        CHECK(has_bytes(res.text, res.text_len, sar_op, sizeof(sar_op)));
        CHECK(has_bytes(res.text, res.text_len, shr_op, sizeof(shr_op)));
        CHECK(has_bytes(res.text, res.text_len, shl_op, sizeof(shl_op)));
    }
    tinycc_result_free(&res);

    // Short-circuit && / || compile with conditional branches.
    CHECK_EQ_U(compile_ok_src(
        "int side;\n"
        "int bump(void) { side++; return side; }\n"
        "int f(int a, int b) {\n"
        "  int r = (a && bump()) + (b || bump());\n"
        "  int t = a ? (b ? 1 : 2) : 3;\n"
        "  return r + t + side;\n"
        "}\n"
        "int main(void) { return f(1, 0); }\n"), 0);

    // Static locals are mangled uniquely and land in .data/.bss.
    CHECK_EQ_U(tinycc_compile(
        "int f(void) { static int x = 1; x++; return x; }\n"
        "int g(void) { static int x = 2; return x; }\n"
        "int h(void) { static int z; return z; }\n"
        "int main(void) { return f() + g() + h(); }\n", &res), 0);
    if (res.elf != NULL) {
        const tinycc_symbol_t *x0 = find_sym(&res, "static_0_x");
        const tinycc_symbol_t *x1 = find_sym(&res, "static_1_x");
        const tinycc_symbol_t *z = find_sym(&res, "static_2_z");
        CHECK(x0 != NULL && x1 != NULL && z != NULL);
        if (x0 && x1 && z) {
            CHECK_EQ_U(x0->size, 4);
            CHECK_EQ_U(x1->size, 4);
            CHECK_EQ_U(rd32(res.data + (x0->addr - res.data_addr)), 1);
            CHECK_EQ_U(rd32(res.data + (x1->addr - res.data_addr)), 2);
            CHECK(strcmp(z->section, ".bss") == 0);
            CHECK(z->addr >= res.bss_addr && z->addr < res.bss_addr + res.bss_len);
        }
    }
    tinycc_result_free(&res);
    CHECK_EQ_U(compile_ok_src(
        "int f(void) { static int a[2] = {5, 7}; a[0]++; return a[0] + a[1]; }\n"
        "struct S { int a; };\n"
        "int g(void) { static struct S s = { .a = 3 }; return s.a; }\n"
        "int main(void) { return f() + g(); }\n"), 0);

    // Global char* initializer is relocated to the string literal in .data.
    CHECK_EQ_U(tinycc_compile(
        "char *sp = \"hello\";\n"
        "int main(void) { return sp[0]; }\n", &res), 0);
    if (res.elf != NULL) {
        const tinycc_symbol_t *sp = find_sym(&res, "sp");
        CHECK(sp != NULL && sp->size == 8);
        if (sp != NULL) {
            size_t off = (size_t)(sp->addr - res.data_addr);
            uint64_t ptr = rd64(res.data + off);
            CHECK(ptr >= res.data_addr && ptr < res.data_addr + res.data_len);
            if (ptr >= res.data_addr && ptr + 6 <= res.data_addr + res.data_len)
                CHECK(memcmp(res.data + (ptr - res.data_addr), "hello", 6) == 0);
        }
    }
    tinycc_result_free(&res);

    // Global scalar/aggregate initializers land as expected in .data/.bss.
    CHECK_EQ_U(tinycc_compile(
        "int gi = -5;\n"
        "unsigned char guc = 300;\n"
        "_Bool gb = 7;\n"
        "long gl = 0x1122334455667788L;\n"
        "int garr[5] = { [2] = 22, [4] = 44 };\n"
        "struct S { int a; int b; };\n"
        "struct S gs = { .b = 2, .a = 1 };\n"
        "union U { int i; char c[4]; };\n"
        "union U gu = { .i = 0x01020304 };\n"
        "struct B { unsigned a : 3; unsigned b : 5; };\n"
        "struct B gbf = { .a = 5, .b = 17 };\n"
        "int add(int a, int b) { return a + b; }\n"
        "int (*gfp)(int, int) = add;\n"
        "int main(void) { return gi + guc + gb + (int)gl + garr[2] + garr[4]\n"
        "                       + gs.a + gs.b + gu.c[0] + gbf.a + gbf.b + gfp(1, 2); }\n",
        &res), 0);
    if (res.elf != NULL) {
        const tinycc_symbol_t *s;
        s = find_sym(&res, "gi");
        CHECK(s && rd32(res.data + (s->addr - res.data_addr)) == 0xfffffffbu);
        s = find_sym(&res, "guc");
        CHECK(s && res.data[s->addr - res.data_addr] == 44);
        s = find_sym(&res, "gb");
        CHECK(s && res.data[s->addr - res.data_addr] == 1);
        s = find_sym(&res, "gl");
        CHECK(s && rd64(res.data + (s->addr - res.data_addr)) ==
                       0x1122334455667788ULL);
        s = find_sym(&res, "garr");
        CHECK(s && s->size == 20);
        if (s) {
            size_t o = (size_t)(s->addr - res.data_addr);
            CHECK_EQ_U(rd32(res.data + o + 0), 0);
            CHECK_EQ_U(rd32(res.data + o + 8), 22);
            CHECK_EQ_U(rd32(res.data + o + 16), 44);
        }
        s = find_sym(&res, "gs");
        CHECK(s && s->size == 8);
        if (s) {
            size_t o = (size_t)(s->addr - res.data_addr);
            CHECK_EQ_U(rd32(res.data + o + 0), 1);
            CHECK_EQ_U(rd32(res.data + o + 4), 2);
        }
        s = find_sym(&res, "gu");
        CHECK(s && s->size == 4);
        if (s) {
            size_t o = (size_t)(s->addr - res.data_addr);
            static const uint8_t expect[4] = {0x04, 0x03, 0x02, 0x01};
            CHECK(memcmp(res.data + o, expect, 4) == 0);
        }
        s = find_sym(&res, "gbf");
        CHECK(s && s->size == 4);
        if (s)
            CHECK_EQ_U(rd32(res.data + (s->addr - res.data_addr)), 0x8d);
        const tinycc_symbol_t *fp = find_sym(&res, "gfp");
        const tinycc_symbol_t *add = find_sym(&res, "add");
        CHECK(fp && add);
        if (fp && add) {
            uint64_t val = rd64(res.data + (fp->addr - res.data_addr));
            CHECK_EQ_U(val, add->addr);
        }
    }
    tinycc_result_free(&res);

    // Local initializers: nested arrays/structs, incomplete arrays, strings.
    CHECK_EQ_U(compile_ok_src(
        "struct A { int x; int y; };\n"
        "struct B { struct A a; int z; };\n"
        "int main(void) {\n"
        "  int a[] = { 1, 2, 3 };\n"
        "  int m[2][3] = {{1,2,3},{4,5,6}};\n"
        "  struct B b = { {1,2}, 3 };\n"
        "  struct B c = b;\n"
        "  union U { int i; char c[4]; };\n"
        "  union U u = { .i = 1 };\n"
        "  char s[] = \"hello\";\n"
        "  char *p = s;\n"
        "  int arr[4] = { [1] = 11, [3] = 33 };\n"
        "  _Static_assert(sizeof(a) == 12, \"\");\n"
        "  _Static_assert(sizeof(s) == 6, \"\");\n"
        "  return a[2] + m[1][2] + c.a.x + b.z + u.c[0] + p[0] + arr[1] + arr[3];\n"
        "}\n"), 0);

    // Initializer error paths.
    CHECK(compile_fails_src("int x = 1; int y = x; int main(void){return 0;}\n",
                            "global initializer is not constant"));
    CHECK(compile_fails_src("int g; int *p = &g; int main(void){return 0;}\n",
                            "global initializer is not constant"));
    CHECK(compile_fails_src("struct S { int a; }; struct S s = 0;\n"
                            "int main(void){return 0;}\n",
                            "struct global initializer unsupported"));
    CHECK(compile_fails_src("int g[2] = 1; int main(void){return 0;}\n",
                            "array global needs a string initializer"));
    CHECK(compile_fails_src("int g[2] = { [5] = 1 }; int main(void){return 0;}\n",
                            "bad array designator"));
    CHECK(compile_fails_src("int main(void){ int a[2] = { [5] = 1 }; return 0; }\n",
                            "bad array designator"));
    CHECK(compile_fails_src("struct S { int a; };\n"
                            "int main(void){ struct S s = 0; return 0; }\n",
                            "not an lvalue"));
    CHECK(compile_fails_src("int main(void){ int a[]; return 0; }\n",
                            "incomplete array type needs string initializer"));
    CHECK(compile_fails_src("struct S { int a; }; struct S g = 1;\n"
                            "int main(void){return 0;}\n",
                            "struct global initializer unsupported"));
    CHECK(compile_fails_src("int g[2] = {1,2,3}; int main(void){return 0;}\n",
                            NULL));
    CHECK(compile_fails_src("int main(void){ int a[2] = {1,2,3}; return 0; }\n",
                            NULL));
}

// ---------------------------------------------------------------------------
// Stack canary code generation
// ---------------------------------------------------------------------------

static void test_tinycc_stack_canaries(void)
{
    tinycc_result_t res;
    const char *src =
        "int framed(int a, int b) {\n"
        "  int x = a + b;\n"
        "  char buf[16];\n"
        "  buf[0] = (char)x;\n"
        "  return buf[0] + x;\n"
        "}\n"
        "int tiny(void) { return 42; }\n"
        "int main(void) { return framed(1, 2) + tiny(); }\n";
    CHECK_EQ_U(tinycc_compile(src, &res), 0);
    if (res.elf != NULL) {
        const tinycc_symbol_t *fr = find_sym(&res, "framed");
        const tinycc_symbol_t *tiny = find_sym(&res, "tiny");
        CHECK(fr != NULL && tiny != NULL);
        if (fr != NULL) {
            uint64_t off = fr->addr - res.text_addr;
            uint64_t canary = 0x595e9fbd94fda766ULL ^ res.text_addr ^ off;
            uint8_t setup[17];
            setup[0] = 0x48; setup[1] = 0xb8;
            for (int i = 0; i < 8; i++)
                setup[2 + i] = (uint8_t)(canary >> (8 * i));
            setup[10] = 0x48; setup[11] = 0x89; setup[12] = 0x85;
            setup[13] = 0xf8; setup[14] = 0xff; setup[15] = 0xff; setup[16] = 0xff;
            CHECK(has_bytes(res.text, res.text_len, setup, sizeof(setup)));
            uint8_t check[21];
            check[0] = 0x48; check[1] = 0x8b; check[2] = 0x95;
            check[3] = 0xf8; check[4] = 0xff; check[5] = 0xff; check[6] = 0xff;
            check[7] = 0x48; check[8] = 0xb9;
            for (int i = 0; i < 8; i++)
                check[9 + i] = (uint8_t)(canary >> (8 * i));
            check[17] = 0x48; check[18] = 0x39; check[19] = 0xca;
            check[20] = 0x0f;
            CHECK(has_bytes(res.text, res.text_len, check, sizeof(check)));
            static const uint8_t ud2[] = {0x0f, 0x0b};
            CHECK(has_bytes(res.text, res.text_len, ud2, sizeof(ud2)));
        }
        if (tiny != NULL) {
            uint64_t off = tiny->addr - res.text_addr;
            CHECK(off + 4 <= res.text_len);
            if (off + 4 <= res.text_len) {
                CHECK_EQ_U(res.text[off], 0x55);
                CHECK_EQ_U(res.text[off + 1], 0x48);
                CHECK_EQ_U(res.text[off + 2], 0x89);
                CHECK_EQ_U(res.text[off + 3], 0xe5);
            }
        }
    }
    tinycc_result_free(&res);

    // No locals/params -> no canary at all.
    CHECK_EQ_U(tinycc_compile(
        "int tiny(void) { return 42; }\n"
        "int main(void) { return tiny(); }\n", &res), 0);
    if (res.elf != NULL) {
        static const uint8_t ud2[] = {0x0f, 0x0b};
        CHECK(!has_bytes(res.text, res.text_len, ud2, sizeof(ud2)));
    }
    tinycc_result_free(&res);

    // Naked functions have no prologue/canary/ud2; body is just its code.
    CHECK_EQ_U(tinycc_compile(
        "__attribute__((naked)) int n(void) {}\n"
        "int main(void) { return n(); }\n", &res), 0);
    if (res.elf != NULL) {
        const tinycc_symbol_t *n = find_sym(&res, "n");
        CHECK(n != NULL);
        if (n != NULL) {
            uint64_t off = n->addr - res.text_addr;
            CHECK(off + 3 <= res.text_len);
            if (off + 3 <= res.text_len) {
                static const uint8_t body[] = {0x31, 0xc0, 0xc3};
                CHECK(memcmp(res.text + off, body, 3) == 0);
            }
        }
        static const uint8_t ud2[] = {0x0f, 0x0b};
        CHECK(!has_bytes(res.text, res.text_len, ud2, sizeof(ud2)));
    }
    tinycc_result_free(&res);

    // Canary is derived from text_base and function offset; same input/base is
    // deterministic, different bases produce different canary immediates.
    const char *det_src = "int f(void) { int x = 1; return x; }\n"
                          "int main(void) { return f(); }\n";
    tinycc_result_t r1, r2, r3;
    CHECK_EQ_U(tinycc_compile_at(det_src, 0x400000ULL, &r1), 0);
    CHECK_EQ_U(tinycc_compile_at(det_src, 0x400000ULL, &r2), 0);
    CHECK_EQ_U(tinycc_compile_at(det_src, 0x800000ULL, &r3), 0);
    if (r1.elf && r2.elf && r3.elf) {
        CHECK_EQ_U(r1.text_len, r2.text_len);
        CHECK(r1.text_len == r2.text_len &&
              memcmp(r1.text, r2.text, r1.text_len) == 0);
        const tinycc_symbol_t *f1 = find_sym(&r1, "f");
        const tinycc_symbol_t *f3 = find_sym(&r3, "f");
        CHECK(f1 != NULL && f3 != NULL);
        if (f1 && f3) {
            uint64_t c1 = 0x595e9fbd94fda766ULL ^ r1.text_addr ^
                          (f1->addr - r1.text_addr);
            uint64_t c3 = 0x595e9fbd94fda766ULL ^ r3.text_addr ^
                          (f3->addr - r3.text_addr);
            CHECK(c1 != c3);
            CHECK(has_u64_le(r1.text, r1.text_len, c1));
            CHECK(has_u64_le(r3.text, r3.text_len, c3));
            CHECK(!has_u64_le(r1.text, r1.text_len, c3));
        }
    }
    tinycc_result_free(&r1);
    tinycc_result_free(&r2);
    tinycc_result_free(&r3);

    // Interrupt handlers save/restore registers and end in iretq; with locals
    // they also get a canary check.
    CHECK_EQ_U(tinycc_compile(
        "__attribute__((interrupt)) void intr(void) { int x = 1; (void)x; }\n"
        "int main(void) { return 0; }\n", &res), 0);
    if (res.elf != NULL) {
        static const uint8_t ud2[] = {0x0f, 0x0b};
        static const uint8_t iretq[] = {0x48, 0xcf};
        CHECK(has_bytes(res.text, res.text_len, ud2, sizeof(ud2)));
        CHECK(has_bytes(res.text, res.text_len, iretq, sizeof(iretq)));
    }
    tinycc_result_free(&res);
    CHECK_EQ_U(tinycc_compile(
        "__attribute__((interrupt)) void intr(void) { }\n"
        "int main(void) { return 0; }\n", &res), 0);
    if (res.elf != NULL) {
        static const uint8_t ud2[] = {0x0f, 0x0b};
        static const uint8_t iretq[] = {0x48, 0xcf};
        CHECK(!has_bytes(res.text, res.text_len, ud2, sizeof(ud2)));
        CHECK(has_bytes(res.text, res.text_len, iretq, sizeof(iretq)));
    }
    tinycc_result_free(&res);
}

// ---------------------------------------------------------------------------
// Error handling and public API edge cases
// ---------------------------------------------------------------------------

static void test_tinycc_errors_and_api(void)
{
    tinycc_result_t res;
    CHECK_EQ_U(tinycc_compile(NULL, &res), -1);
    CHECK(strstr(res.err, "null source") != NULL);
    CHECK(res.elf == NULL && res.text == NULL && res.data == NULL);
    tinycc_result_free(&res);
    tinycc_result_free(&res); // double free is safe

    CHECK_EQ_U(tinycc_compile("int main(void){return 0;}\n", NULL), -1);
    CHECK_EQ_U(tinycc_compile_ex("int main(void){return 0;}\n", 0x400000ULL,
                                 NULL, NULL, NULL), -1);
    CHECK_EQ_U(tinycc_compile_ex(NULL, 0x400000ULL, NULL, NULL, &res), -1);
    CHECK(strstr(res.err, "null source") != NULL);
    tinycc_result_free(&res);
    CHECK_EQ_U(tinycc_find_symbol(NULL, "main", NULL, NULL, NULL), -1);
    tinycc_result_free(NULL);

    CHECK_EQ_U(tinycc_compile("int main(void){return 0;}\n", &res), 0);
    if (res.elf != NULL) {
        uint64_t addr = 0, size = 0;
        int kind = 0;
        CHECK_EQ_U(tinycc_find_symbol(&res, "main", &addr, &size, &kind), 0);
        CHECK_EQ_U(kind, 1);
        CHECK_EQ_U(tinycc_find_symbol(&res, "main", NULL, NULL, NULL), 0);
        CHECK_EQ_U(tinycc_find_symbol(&res, NULL, &addr, NULL, NULL), -1);
        CHECK_EQ_U(tinycc_find_symbol(&res, "missing", NULL, NULL, NULL), -1);
    }
    tinycc_result_free(&res);

    // Failed compiles leave a zeroed result, report a line where applicable,
    // and are safe to free twice.
    CHECK(tinycc_compile("int main(void) {\n  return 0x;\n}\n", &res) != 0);
    CHECK(res.err[0] != 0);
    CHECK_EQ_U(res.line, 2);
    CHECK(res.elf == NULL && res.text == NULL && res.data == NULL &&
          res.syms == NULL && res.sym_names == NULL && res.nsyms == 0);
    tinycc_result_free(&res);
    tinycc_result_free(&res);

    // Deterministic errors and no crashes over repeated failed compiles.
    const char *bad = "int main(void) { return missing; }\n";
    tinycc_result_t a, b;
    CHECK(tinycc_compile(bad, &a) != 0);
    char first_err[160];
    strncpy(first_err, a.err, sizeof(first_err) - 1);
    first_err[sizeof(first_err) - 1] = 0;
    tinycc_result_free(&a);
    for (int i = 0; i < 32; i++) {
        CHECK(tinycc_compile(bad, &b) != 0);
        CHECK(strcmp(b.err, first_err) == 0);
        tinycc_result_free(&b);
    }

    // Assorted failure classes with clean diagnostics.
    CHECK(compile_fails_src("int g;\n", "no functions to compile"));
    CHECK(compile_fails_src("int f(void){return 1;}\n"
                            "int f(void){return 2;}\nint main(void){return 0;}\n",
                            "duplicate function definition"));
    CHECK(compile_fails_src("int f(void);\nint main(void){return f();}\n",
                            "call to undefined function"));
    CHECK(compile_fails_src("int main(void) { float x = 1; return 0; }\n", NULL));
    CHECK(compile_fails_src("double f(void) { return 1; }\nint main(void){return 0;}\n",
                            "expected type"));
    CHECK(compile_fails_src("int main(void) { __asm__(\"nop\"); return 0; }\n", NULL));
    CHECK(compile_fails_src("struct S { int a; };\n"
                            "int main(void) { struct S s = (struct S){1}; return s.a; }\n",
                            NULL));
    CHECK(compile_fails_src("int main(void) { return 1; }\n"
                            "int bad(void) { return 0x; }\n", "bad hex literal"));
}

// ---------------------------------------------------------------------------
// ELF output and kernel image builder
// ---------------------------------------------------------------------------

static uint64_t align_up64(uint64_t v, uint64_t a)
{
    return (v + a - 1) & ~(a - 1);
}

static void test_tinycc_elf_and_kernel_image(void)
{
    tinycc_result_t res;
    const char *elf_src =
        "int gdata = 0x12345678;\n"
        "int gbss;\n"
        "char msg[] = \"hi\";\n"
        "int add(int a, int b) { return a + b; }\n"
        "int main(void) { return add(gdata, gbss) + msg[0]; }\n";
    CHECK_EQ_U(tinycc_compile_at(elf_src, 0x600000ULL, &res), 0);
    if (res.elf != NULL) {
        CHECK_EQ_U(res.text_addr, 0x600000ULL);
        CHECK(res.data_addr % 4096 == 0);
        CHECK(res.data_addr >= res.text_addr + res.text_len);
        CHECK(res.bss_addr % 4096 == 0);
        CHECK(res.bss_addr >= res.data_addr + res.data_len);
        CHECK(res.entry >= res.text_addr &&
              res.entry < res.text_addr + res.text_len);

        const uint8_t *e = res.elf;
        CHECK_EQ_U(e[0], 0x7f);
        CHECK_EQ_U(e[1], 'E');
        CHECK_EQ_U(e[2], 'L');
        CHECK_EQ_U(e[3], 'F');
        CHECK_EQ_U(e[4], 2);
        CHECK_EQ_U(e[5], 1);
        CHECK_EQ_U(e[6], 1);
        CHECK_EQ_U(rd16(e + 16), 2);
        CHECK_EQ_U(rd16(e + 18), 62);
        CHECK_EQ_U(rd32(e + 20), 1);
        CHECK_EQ_U(rd64(e + 24), res.entry);
        CHECK_EQ_U(rd64(e + 32), 0);
        CHECK_EQ_U(rd16(e + 52), 64);
        CHECK_EQ_U(rd16(e + 54), 0);
        CHECK_EQ_U(rd16(e + 56), 0);
        CHECK_EQ_U(rd16(e + 58), 64);
        CHECK_EQ_U(rd16(e + 60), 5);
        CHECK_EQ_U(rd16(e + 62), 4);
        uint64_t shoff = rd64(e + 40);
        CHECK(shoff > 0 && shoff + 5 * 64 <= res.elf_len);

        const uint8_t *sh = elf_find_section(&res, ".text");
        CHECK(sh != NULL);
        if (sh) {
            CHECK_EQ_U(rd32(sh + 4), 1);
            CHECK_EQ_U(rd32(sh + 8) & 7, 6);
            CHECK_EQ_U(rd64(sh + 16), res.text_addr);
            uint64_t off = rd64(sh + 24);
            CHECK_EQ_U(rd64(sh + 32), res.text_len);
            CHECK(off + res.text_len <= res.elf_len);
            CHECK(memcmp(e + off, res.text, res.text_len) == 0);
            CHECK(rd64(sh + 48) >= 16);
        }
        sh = elf_find_section(&res, ".data");
        CHECK(sh != NULL);
        if (sh) {
            CHECK_EQ_U(rd32(sh + 4), 1);
            CHECK_EQ_U(rd32(sh + 8) & 7, 3);
            CHECK_EQ_U(rd64(sh + 16), res.data_addr);
            uint64_t off = rd64(sh + 24);
            CHECK_EQ_U(rd64(sh + 32), res.data_len);
            CHECK(off + res.data_len <= res.elf_len);
            CHECK(memcmp(e + off, res.data, res.data_len) == 0);
        }
        sh = elf_find_section(&res, ".bss");
        CHECK(sh != NULL);
        if (sh) {
            CHECK_EQ_U(rd32(sh + 4), 8);
            CHECK_EQ_U(rd32(sh + 8) & 7, 3);
            CHECK_EQ_U(rd64(sh + 16), res.bss_addr);
            CHECK_EQ_U(rd64(sh + 32), res.bss_len);
        }
        sh = elf_find_section(&res, ".shstrtab");
        CHECK(sh != NULL);
        if (sh) {
            CHECK_EQ_U(rd32(sh + 4), 3);
            CHECK_EQ_U(rd64(sh + 8), 0);
        }

        // Entry stub: call main followed by the task-exit syscall sequence.
        const tinycc_symbol_t *main_s = find_sym(&res, "main");
        CHECK(main_s != NULL);
        if (main_s != NULL) {
            size_t off = (size_t)(res.entry - res.text_addr);
            CHECK(off + 18 <= res.text_len);
            if (off + 18 <= res.text_len) {
                CHECK_EQ_U(res.text[off], 0xe8);
                int32_t rel = (int32_t)rd32(res.text + off + 1);
                uint64_t target = res.entry + 5 + (uint64_t)(int64_t)rel;
                CHECK_EQ_U(target, main_s->addr);
                static const uint8_t tail[] =
                    {0x45, 0x31, 0xed, 0x41, 0xbc, 0x07, 0x00, 0x00,
                     0x00, 0x0f, 0x05, 0xeb, 0xfe};
                CHECK(memcmp(res.text + off + 5, tail, sizeof(tail)) == 0);
            }
        }

        const tinycc_symbol_t *gd = find_sym(&res, "gdata");
        const tinycc_symbol_t *gb = find_sym(&res, "gbss");
        const tinycc_symbol_t *msg = find_sym(&res, "msg");
        CHECK(gd && gd->kind == 2 && gd->size == 4 &&
              gd->addr >= res.data_addr &&
              gd->addr < res.data_addr + res.data_len);
        CHECK(gb && gb->kind == 2 && gb->size == 4 &&
              gb->addr >= res.bss_addr &&
              gb->addr < res.bss_addr + res.bss_len);
        CHECK(msg && msg->kind == 2 && msg->size == 3);
    }
    tinycc_result_free(&res);

    // Explicit entry attribute overrides main and skips the _start stub.
    CHECK_EQ_U(tinycc_compile(
        "__attribute__((entry)) int alt(void) { return 7; }\n"
        "int main(void) { return 0; }\n", &res), 0);
    if (res.elf != NULL) {
        const tinycc_symbol_t *alt = find_sym(&res, "alt");
        CHECK(alt != NULL && res.entry == alt->addr);
    }
    tinycc_result_free(&res);

    // Explicit text base changes all virtual addresses consistently.
    tinycc_result_t rlow, rhigh;
    CHECK_EQ_U(tinycc_compile_at("int main(void){return 0;}\n",
                                 0x600000ULL, &rlow), 0);
    CHECK_EQ_U(tinycc_compile_at("int main(void){return 0;}\n",
                                 0x800000ULL, &rhigh), 0);
    if (rlow.elf && rhigh.elf) {
        uint64_t a1 = 0, a2 = 0;
        CHECK_EQ_U(tinycc_find_symbol(&rlow, "main", &a1, NULL, NULL), 0);
        CHECK_EQ_U(tinycc_find_symbol(&rhigh, "main", &a2, NULL, NULL), 0);
        CHECK_EQ_U(a2 - a1, 0x200000ULL);
        CHECK_EQ_U(rlow.text_addr, 0x600000ULL);
        CHECK_EQ_U(rhigh.text_addr, 0x800000ULL);
    }
    tinycc_result_free(&rlow);
    tinycc_result_free(&rhigh);

    // ---- Kernel image builder ------------------------------------------------
    const uint64_t KERNEL_VADDR = 0xFFFFFFFF80000000ULL;
    const char *ksrc =
        "typedef unsigned long uint64_t;\n"
        "uint64_t tinycc_kernel_end_phys = 0;\n"
        "__percore long pc_slot;\n"
        "__attribute__((section(\".custom_data\"))) int custom_g = 7;\n"
        "int data_g = 5;\n"
        "int bss_g;\n"
        "__attribute__((weak)) int weak_g = 3;\n"
        "__attribute__((visibility(\"hidden\"))) int hidden_g = 4;\n"
        "__attribute__((export(\"iface_main\"))) int main(void) {\n"
        "  return data_g + bss_g + custom_g;\n"
        "}\n"
        "void *tramp_stack;\n"
        "__attribute__((weak)) void smp_bootstrap(void) { }\n"
        "__attribute__((weak)) int weak_fn(void) { return 1; }\n"
        "int main_helper(void) { return 2; }\n";
    tinycc_result_t kres;
    CHECK_EQ_U(tinycc_compile_at(ksrc, KERNEL_VADDR, &kres), 0);
    tinycc_asm_result_t asmres;
    memset(&asmres, 0, sizeof(asmres));
    int arc = tinycc_assemble_boot(tinycc_boot_asm, tinycc_trampoline_asm,
                                   &asmres);
    CHECK_EQ_U(arc, 0);
    if (arc == 0 && kres.elf != NULL) {
        uint8_t *img = NULL;
        size_t img_len = 0;
        tinycc_kernel_image_info_t info;
        memset(&info, 0, sizeof(info));
        int brc = tinycc_kernel_image_build(&kres, &asmres, &img, &img_len,
                                            &info);
        CHECK_EQ_U(brc, 0);
        if (brc == 0 && img != NULL) {
            uint64_t main_addr = 0, tramp_stack_addr = 0, smp_addr = 0;
            uint64_t end_addr = 0;
            CHECK_EQ_U(tinycc_find_symbol(&kres, "main", &main_addr, NULL, NULL), 0);
            CHECK_EQ_U(tinycc_find_symbol(&kres, "tramp_stack", &tramp_stack_addr,
                                          NULL, NULL), 0);
            CHECK_EQ_U(tinycc_find_symbol(&kres, "smp_bootstrap", &smp_addr,
                                          NULL, NULL), 0);
            CHECK_EQ_U(tinycc_find_symbol(&kres, "tinycc_kernel_end_phys",
                                          &end_addr, NULL, NULL), 0);
            uint64_t kernel_end_phys = kres.bss_addr + kres.bss_len - KERNEL_VADDR;
            CHECK_EQ_U(info.entry, asmres.entry);
            CHECK_EQ_U(info.kernel_end_phys, kernel_end_phys);
            CHECK_EQ_U(info.main_addr, main_addr);
            CHECK_EQ_U(info.tramp_stack_addr, tramp_stack_addr);
            CHECK_EQ_U(info.smp_bootstrap_addr, smp_addr);
            CHECK_EQ_U(info.text_addr, kres.text_addr);
            CHECK_EQ_U(info.text_len, kres.text_len);
            CHECK_EQ_U(info.data_addr, kres.data_addr);
            CHECK_EQ_U(info.data_len, kres.data_len);
            CHECK_EQ_U(info.bss_addr, kres.bss_addr);
            CHECK_EQ_U(info.bss_len, kres.bss_len);
            CHECK_EQ_U(info.percore_len, kres.percore_len);

            CHECK(img_len > 0 && img_len < 1024 * 1024);
            CHECK_EQ_U(img[0], 0x7f);
            CHECK_EQ_U(img[1], 'E');
            CHECK_EQ_U(img[2], 'L');
            CHECK_EQ_U(img[3], 'F');
            CHECK_EQ_U(rd16(img + 16), 2);
            CHECK_EQ_U(rd16(img + 18), 62);
            CHECK_EQ_U(rd64(img + 24), asmres.entry);
            CHECK_EQ_U(rd64(img + 32), 64);
            CHECK_EQ_U(rd16(img + 54), 56);
            CHECK_EQ_U(rd16(img + 56), 7);
            CHECK_EQ_U(rd16(img + 58), 64);
            CHECK_EQ_U(rd16(img + 60), 12);
            CHECK_EQ_U(rd16(img + 62), 10);

            uint64_t shoff = rd64(img + 40);
            CHECK(shoff + 12 * 64 <= img_len);
            uint64_t shstr_off = rd64(img + shoff + 10 * 64 + 24);
            CHECK(shstr_off < img_len);

            // Program headers.
            const uint8_t *ph = img + 64;
            uint64_t boot_off = rd64(ph + 0 * 56 + 8);
            uint64_t tramp_off = rd64(ph + 2 * 56 + 8);
            uint64_t tstack_off = rd64(ph + 3 * 56 + 8);
            uint64_t text_off = rd64(ph + 4 * 56 + 8);
            uint64_t data_off = rd64(ph + 5 * 56 + 8);
            uint64_t bss_off = rd64(ph + 6 * 56 + 8);
            CHECK_EQ_U(boot_off, 0x1000);
            CHECK_EQ_U(tramp_off, align_up64(boot_off + asmres.boot_len, 16));
            CHECK_EQ_U(tstack_off, align_up64(tramp_off + asmres.tramp_len, 16));
            CHECK_EQ_U(text_off, align_up64(tstack_off + 0x7000, 16));
            CHECK_EQ_U(data_off, align_up64(text_off + kres.text_len, 16));
            CHECK_EQ_U(bss_off, align_up64(data_off + kres.data_len, 0x1000));

            struct { uint32_t flags; uint64_t vaddr, paddr, filesz, memsz, align; } exp_ph[7] = {
                {7, 0x100000ULL, 0x100000ULL, asmres.boot_len, 0x1000ULL, 0x1000},
                {6, 0x101000ULL, 0x101000ULL, 0, 0x44000ULL, 0x1000},
                {5, 0xF000ULL, 0xF000ULL, asmres.tramp_len, asmres.tramp_len, 8},
                {6, 0x10000ULL, 0x10000ULL, 0x7000ULL, 0x7000ULL, 1},
                {5, kres.text_addr, kres.text_addr - KERNEL_VADDR,
                 kres.text_len, kres.text_len, 16},
                {6, kres.data_addr, kres.data_addr - KERNEL_VADDR,
                 kres.data_len, kres.data_len, 16},
                {6, kres.bss_addr, kres.bss_addr - KERNEL_VADDR,
                 0, kres.bss_len, 0x1000},
            };
            for (int i = 0; i < 7; i++) {
                const uint8_t *p = ph + i * 56;
                CHECK_EQ_U(rd32(p + 0), 1);
                CHECK_EQ_U(rd32(p + 4), exp_ph[i].flags);
                CHECK_EQ_U(rd64(p + 16), exp_ph[i].vaddr);
                CHECK_EQ_U(rd64(p + 24), exp_ph[i].paddr);
                CHECK_EQ_U(rd64(p + 32), exp_ph[i].filesz);
                CHECK_EQ_U(rd64(p + 40), exp_ph[i].memsz);
                CHECK_EQ_U(rd64(p + 48), exp_ph[i].align);
            }

            // Boot/trampoline blobs copied and relocation-patched.
            CHECK(boot_off + asmres.boot_len <= img_len);
            CHECK(tramp_off + asmres.tramp_len <= img_len);
            CHECK(memcmp(img + boot_off, asmres.boot, asmres.boot_len) != 0 ||
                   asmres.nrelocs == 0);
            for (int ri = 0; ri < asmres.nrelocs; ri++) {
                const tinycc_asm_reloc_t *rel = &asmres.relocs[ri];
                uint64_t sym_addr = 0;
                CHECK_EQ_U(tinycc_find_symbol(&kres, rel->name, &sym_addr,
                                              NULL, NULL), 0);
                uint64_t base = rel->target == 0 ? boot_off : tramp_off;
                CHECK(base + rel->offset + 4 <= img_len);
                CHECK_EQ_U(rd32(img + base + rel->offset), (uint32_t)sym_addr);
            }

            // Sentinel in .data was patched in the image, not in the source
            // result buffer.
            CHECK(end_addr >= kres.data_addr &&
                  end_addr + 8 <= kres.data_addr + kres.data_len);
            size_t sent_off = (size_t)(end_addr - kres.data_addr);
            CHECK_EQ_U(rd64(kres.data + sent_off), 0);
            CHECK_EQ_U(rd64(img + data_off + sent_off), kernel_end_phys);

            // Section headers: names, types, flags and key addresses/sizes.
            static const char *const exp_names[12] = {
                "", ".multiboot", ".bootstrap_stack", ".trampoline_code",
                ".trampoline_stack", ".text", ".data", ".bss", ".symtab",
                ".strtab", ".shstrtab", ".trampoline_data",
            };
            static const uint32_t exp_type[12] = {
                0, 1, 8, 1, 1, 1, 1, 8, 2, 3, 3, 1,
            };
            static const uint64_t exp_flags[12] = {
                0, 6, 3, 6, 3, 6, 3, 3, 0, 0, 0, 6,
            };
            for (int i = 0; i < 12; i++) {
                const uint8_t *sh = img + shoff + (uint64_t)i * 64;
                if (i > 0) {
                    uint32_t noff = rd32(sh);
                    CHECK(strcmp((const char *)(img + shstr_off + noff),
                                 exp_names[i]) == 0);
                }
                CHECK_EQ_U(rd32(sh + 4), exp_type[i]);
                CHECK_EQ_U(rd64(sh + 8), exp_flags[i]);
            }
            CHECK_EQ_U(rd64(img + shoff + 1 * 64 + 16),
                       0xF000ULL + asmres.multiboot_off);
            CHECK_EQ_U(rd64(img + shoff + 1 * 64 + 24),
                       tramp_off + asmres.multiboot_off);
            CHECK_EQ_U(rd64(img + shoff + 11 * 64 + 16),
                       0xF000ULL + asmres.trampoline_data_off);
            CHECK_EQ_U(rd64(img + shoff + 5 * 64 + 16), kres.text_addr);
            CHECK_EQ_U(rd64(img + shoff + 5 * 64 + 24), text_off);
            CHECK_EQ_U(rd64(img + shoff + 5 * 64 + 32), kres.text_len);
            CHECK_EQ_U(rd64(img + shoff + 6 * 64 + 16), kres.data_addr);
            CHECK_EQ_U(rd64(img + shoff + 6 * 64 + 24), data_off);
            CHECK_EQ_U(rd64(img + shoff + 6 * 64 + 32), kres.data_len);
            CHECK_EQ_U(rd64(img + shoff + 7 * 64 + 16), kres.bss_addr);
            CHECK_EQ_U(rd64(img + shoff + 7 * 64 + 24), bss_off);
            CHECK_EQ_U(rd64(img + shoff + 7 * 64 + 32), kres.bss_len);

            // Symbol table and string table.
            const uint8_t *symsh = img + shoff + 8 * 64;
            const uint8_t *strsh = img + shoff + 9 * 64;
            uint64_t sym_off = rd64(symsh + 24);
            uint64_t sym_size = rd64(symsh + 32);
            uint64_t str_off = rd64(strsh + 24);
            uint64_t str_size = rd64(strsh + 32);
            CHECK_EQ_U(rd32(symsh + 40), 9); // link -> .strtab
            CHECK_EQ_U(rd32(symsh + 44), 1); // info -> first non-local
            CHECK_EQ_U(rd64(symsh + 56), 24);
            CHECK_EQ_U(sym_size, (kres.nsyms + 1) * 24);
            CHECK_EQ_U(rd64(strsh + 48), 1);
            CHECK(sym_off + sym_size <= img_len);
            CHECK(str_off + str_size <= img_len);
            CHECK_EQ_U(rd32(img + sym_off), 0); // null symbol

            int saw_iface_main = 0, saw_weak_fn = 0, saw_weak_g = 0;
            int saw_hidden_g = 0, saw_pc_slot = 0, saw_bss_g = 0;
            int saw_data_g = 0;
            for (size_t i = 0; i < kres.nsyms; i++) {
                const uint8_t *se = img + sym_off + (i + 1) * 24;
                uint32_t name_off = rd32(se + 0);
                CHECK(name_off < str_size);
                const char *nm = (const char *)(img + str_off + name_off);
                const char *exp_nm = kres.syms[i].export_name[0] != 0
                                         ? kres.syms[i].export_name
                                         : kres.sym_names[i];
                CHECK(strcmp(nm, exp_nm) == 0);
                uint8_t sinfo = se[4];
                uint8_t type = sinfo & 0xf;
                uint8_t bind = sinfo >> 4;
                CHECK_EQ_U(type, kres.syms[i].kind == 1 ? 2 : 1);
                CHECK_EQ_U(bind, (kres.syms[i].binding == 1 ||
                                  (kres.syms[i].flags & TINYCC_SYM_WEAK)) ? 2 : 1);
                CHECK_EQ_U(se[5], kres.syms[i].visibility & 3);
                uint16_t shndx = rd16(se + 6);
                if (kres.syms[i].flags & TINYCC_SYM_PERCORE)
                    CHECK_EQ_U(shndx, 0xfff1);
                else if (kres.syms[i].kind == 1)
                    CHECK_EQ_U(shndx, 5);
                else if (kres.syms[i].addr >= kres.bss_addr &&
                         kres.syms[i].addr < kres.bss_addr + kres.bss_len)
                    CHECK_EQ_U(shndx, 7);
                else
                    CHECK_EQ_U(shndx, 6);
                CHECK_EQ_U(rd64(se + 8), kres.syms[i].addr);
                CHECK_EQ_U(rd64(se + 16), kres.syms[i].size);
                if (strcmp(nm, "iface_main") == 0) saw_iface_main = 1;
                if (strcmp(nm, "weak_fn") == 0) saw_weak_fn = 1;
                if (strcmp(nm, "weak_g") == 0) saw_weak_g = 1;
                if (strcmp(nm, "hidden_g") == 0) saw_hidden_g = 1;
                if (strcmp(nm, "pc_slot") == 0) saw_pc_slot = 1;
                if (strcmp(nm, "bss_g") == 0) saw_bss_g = 1;
                if (strcmp(nm, "data_g") == 0) saw_data_g = 1;
            }
            CHECK(saw_iface_main);
            CHECK(saw_weak_fn);
            CHECK(saw_weak_g);
            CHECK(saw_hidden_g);
            CHECK(saw_pc_slot);
            CHECK(saw_bss_g);
            CHECK(saw_data_g);
            // "main" should have been exported under its export name only.
            int saw_plain_main = 0;
            for (size_t i = 0; i < kres.nsyms; i++) {
                const uint8_t *se = img + sym_off + (i + 1) * 24;
                const char *nm = (const char *)(img + str_off + rd32(se));
                if (strcmp(nm, "main") == 0)
                    saw_plain_main = 1;
            }
            CHECK(!saw_plain_main);

            // Error paths for the image builder.
            uint8_t *dummy = NULL;
            size_t dummy_len = 0;
            tinycc_kernel_image_info_t dinfo;
            CHECK_EQ_U(tinycc_kernel_image_build(NULL, &asmres, &dummy,
                                                 &dummy_len, &dinfo), -1);
            CHECK_EQ_U(tinycc_kernel_image_build(&kres, NULL, &dummy,
                                                 &dummy_len, &dinfo), -1);
            CHECK_EQ_U(tinycc_kernel_image_build(&kres, &asmres, NULL,
                                                 &dummy_len, &dinfo), -1);
            CHECK_EQ_U(tinycc_kernel_image_build(&kres, &asmres, &dummy,
                                                 NULL, &dinfo), -1);
            CHECK_EQ_U(tinycc_kernel_image_build(&kres, &asmres, &dummy,
                                                 &dummy_len, NULL), -1);

            tinycc_asm_result_t bad = asmres;
            tinycc_asm_reloc_t rels[8];
            CHECK(asmres.nrelocs > 0 && asmres.nrelocs <= 8);
            if (asmres.nrelocs > 0 && asmres.nrelocs <= 8) {
                memcpy(rels, asmres.relocs,
                       (size_t)asmres.nrelocs * sizeof(rels[0]));
                bad.relocs = rels;
                strcpy(rels[0].name, "missing_reloc_symbol");
                CHECK_EQ_U(tinycc_kernel_image_build(&kres, &bad, &dummy,
                                                     &dummy_len, &dinfo), -1);
                memcpy(rels, asmres.relocs,
                       (size_t)asmres.nrelocs * sizeof(rels[0]));
                rels[0].offset = 0x100000;
                CHECK_EQ_U(tinycc_kernel_image_build(&kres, &bad, &dummy,
                                                     &dummy_len, &dinfo), -1);
            }
            free(img);
        }
    }
    tinycc_asm_result_free(&asmres);
    tinycc_result_free(&kres);

    // Missing required symbols / sentinel not in .data.
    tinycc_result_t miss;
    CHECK_EQ_U(tinycc_compile_at("int main(void){return 0;}\n",
                                 KERNEL_VADDR, &miss), 0);
    if (miss.elf != NULL && arc == 0) {
        tinycc_asm_result_t ar2;
        memset(&ar2, 0, sizeof(ar2));
        if (tinycc_assemble_boot(tinycc_boot_asm, tinycc_trampoline_asm, &ar2) == 0) {
            uint8_t *img = NULL;
            size_t ilen = 0;
            tinycc_kernel_image_info_t info;
            CHECK_EQ_U(tinycc_kernel_image_build(&miss, &ar2, &img, &ilen,
                                                 &info), -1);
            tinycc_asm_result_free(&ar2);
        }
    }
    tinycc_result_free(&miss);

    CHECK_EQ_U(tinycc_compile_at(
        "typedef unsigned long uint64_t;\n"
        "uint64_t tinycc_kernel_end_phys;\n"
        "int main(void){return 0;}\n"
        "void *tramp_stack;\n"
        "void smp_bootstrap(void){}\n", KERNEL_VADDR, &miss), 0);
    if (miss.elf != NULL && arc == 0) {
        tinycc_asm_result_t ar2;
        memset(&ar2, 0, sizeof(ar2));
        if (tinycc_assemble_boot(tinycc_boot_asm, tinycc_trampoline_asm, &ar2) == 0) {
            uint8_t *img = NULL;
            size_t ilen = 0;
            tinycc_kernel_image_info_t info;
            CHECK_EQ_U(tinycc_kernel_image_build(&miss, &ar2, &img, &ilen,
                                                 &info), -1);
            tinycc_asm_result_free(&ar2);
        }
    }
    tinycc_result_free(&miss);
}

// Regression coverage for review findings (bounds/ABI/dialect fixes).
static void test_tinycc_review_regressions(void)
{
    // String initializers must respect declared array bounds and not shrink
    // fixed-size arrays or write past the end (including the NUL byte).
    CHECK_EQ_U(compile_ok_src(
        "int f(void) { char b[8] = \"12345678\"; return b[7]; }\n"
        "char g[16] = \"hi\";\n"
        "int main(void) { return 0; }\n"), 0);
    CHECK(compile_fails_src(
        "int f(void) { char b[3] = \"abcd\"; return b[0]; }\n"
        "int main(void) { return 0; }\n",
        "string initializer is too long"));
    CHECK(compile_fails_src(
        "char g[3] = \"abcd\";\n"
        "int main(void) { return 0; }\n",
        "string initializer is too long"));
    tinycc_result_t res;
    CHECK_EQ_U(tinycc_compile("char g[16] = \"hi\";\n"
                              "int main(void) { return 0; }\n", &res), 0);
    const tinycc_symbol_t *gs = find_sym(&res, "g");
    CHECK(gs != NULL && gs->size == 16);
    tinycc_result_free(&res);

    // The narrowed Cardinal Kernel C dialect rejects implicit `_Atomic`
    // (explicit __atomic_* / __sync_* intrinsics are required instead).
    CHECK(compile_fails_src(
        "_Atomic int x;\n"
        "int main(void) { return x; }\n",
        "_Atomic is not supported"));

    // Language/layout fixes.
    CHECK_EQ_U(compile_ok_src(
        "struct U { char a[12]; long l; };\n"
        "_Static_assert(sizeof(struct U) == 24, \"struct size\");\n"
        "int main(void) { return 0; }\n"), 0);
    CHECK_EQ_U(compile_ok_src(
        "union V { char a[12]; long l; };\n"
        "_Static_assert(sizeof(union V) == 16, \"union align\");\n"
        "int main(void) { return 0; }\n"), 0);
    CHECK_EQ_U(compile_ok_src(
        "struct __attribute__((packed, aligned(4))) P { char c; int i; };\n"
        "_Static_assert(sizeof(struct P) == 8, \"packed aligned size\");\n"
        "int main(void) { return 0; }\n"), 0);
    CHECK_EQ_U(compile_ok_src(
        "struct __attribute__((packed)) Q { char c; long l; };\n"
        "_Static_assert(sizeof(struct Q) == 9, \"packed size\");\n"
        "int main(void) { return 0; }\n"), 0);
    CHECK_EQ_U(compile_ok_src(
        "typedef __attribute__((packed)) struct { char c; long l; } T;\n"
        "_Static_assert(sizeof(T) == 9, \"pre-struct packed\");\n"
        "int main(void) { return 0; }\n"), 0);
    CHECK_EQ_U(compile_ok_src(
        "struct B { unsigned : 3; unsigned : 0; int x; };\n"
        "int main(void) { return 0; }\n"), 0);
    CHECK_EQ_U(compile_ok_src(
        "struct A { char c; _Alignas(16) int x; };\n"
        "_Static_assert(__builtin_offsetof(struct A, x) == 16, \"member align\");\n"
        "_Static_assert(sizeof(struct A) == 32, \"struct align size\");\n"
        "int main(void) { return 0; }\n"), 0);
    CHECK_EQ_U(compile_ok_src(
        "short sg = 5;\n"
        "int main(void) { return 0; }\n"), 0);
    CHECK_EQ_U(compile_ok_src(
        "_Static_assert(sizeof(\"abc\") == 4, \"string sizeof\");\n"
        "int main(void) { return 0; }\n"), 0);
    CHECK_EQ_U(compile_ok_src(
        "_Static_assert((unsigned char)-1 == 255, \"unsigned cast\");\n"
        "int main(void) { return 0; }\n"), 0);
    CHECK_EQ_U(compile_ok_src(
        "_Static_assert((short)70000 == 4464, \"short cast\");\n"
        "int main(void) { return 0; }\n"), 0);
    CHECK_EQ_U(compile_ok_src(
        "_Static_assert((unsigned int)-1 > 0, \"unsigned cmp\");\n"
        "int main(void) { return 0; }\n"), 0);

    // Address-space enforcement cannot be bypassed through integers, multi-
    // level pointers, conditional expressions, or atomics/MMIO.
    CHECK(compile_fails_src(
        "long f(__user int *p) { return p; }\n"
        "int main(void) { return 0; }\n",
        "implicit conversion between address spaces"));
    CHECK(compile_fails_src(
        "long f(__user int *p) { long x = p; return x; }\n"
        "int main(void) { return 0; }\n",
        "implicit conversion between address spaces"));
    CHECK(compile_fails_src(
        "int f(int *q, int c, __user int *u) { int *p = c ? q : u; return *p; }\n"
        "int main(void) { return 0; }\n",
        "conditional mixes address spaces"));
    CHECK(compile_fails_src(
        "int f(__user int **pp) { long x = pp; return (int)x; }\n"
        "int main(void) { return 0; }\n",
        "implicit conversion between address spaces"));
    CHECK(compile_fails_src(
        "int f(__user int **pp) { int **q = (int **)pp; return **q; }\n"
        "int main(void) { return 0; }\n",
        "invalid cast from address-space pointer"));
    CHECK(compile_fails_src(
        "int f(int __user *p) { return *p; }\n"
        "int main(void) { return 0; }\n",
        "cannot dereference __user pointer directly"));
    CHECK(compile_fails_src(
        "int f(__user int *p) { return __atomic_load_n(p, 0); }\n"
        "int main(void) { return 0; }\n",
        "cannot dereference __user pointer directly"));
    CHECK(compile_fails_src(
        "int f(__user int *p) { __builtin_mmio_write32(p, 1); return 0; }\n"
        "int main(void) { return 0; }\n",
        "cannot dereference __user pointer directly"));

    // Signed right shift must use sar even when the shift count is unsigned.
    tinycc_result_t sr;
    CHECK_EQ_U(tinycc_compile(
        "int f(int a, unsigned b) { return a >> b; }\n"
        "int main(void) { return 0; }\n", &sr), 0);
    if (sr.elf != NULL) {
        static const uint8_t sar_cl[] = {0x48, 0xd3, 0xf8};
        static const uint8_t shr_cl[] = {0x48, 0xd3, 0xe8};
        CHECK(has_bytes(sr.text, sr.text_len, sar_cl, sizeof(sar_cl)));
        CHECK(!has_bytes(sr.text, sr.text_len, shr_cl, sizeof(shr_cl)));
    }
    tinycc_result_free(&sr);

    // 64-bit __sync_lock_test_and_set/release use the full object width.
    tinycc_result_t lk;
    CHECK_EQ_U(tinycc_compile(
        "long f(long *p) { long v = __sync_lock_test_and_set(p, 1); __sync_lock_release(p); return v; }\n"
        "int main(void) { return 0; }\n", &lk), 0);
    if (lk.elf != NULL) {
        static const uint8_t xchg64[] = {0x48, 0x87, 0x07};
        static const uint8_t store64[] = {0x48, 0x89, 0x01};
        CHECK(has_bytes(lk.text, lk.text_len, xchg64, sizeof(xchg64)));
        CHECK(has_bytes(lk.text, lk.text_len, store64, sizeof(store64)));
    }
    tinycc_result_free(&lk);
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
    CHECK_EQ_U(tinycc_compile_ex(tinycc_kernel_src, 0xFFFFFFFF80200000ULL,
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
    // The same real kernel amalgamation links into a bootable image on host.
    if (res.elf != NULL) {
        tinycc_asm_result_t kar;
        memset(&kar, 0, sizeof(kar));
        if (tinycc_assemble_boot(tinycc_boot_asm, tinycc_trampoline_asm, &kar) == 0) {
            uint8_t *kimg = NULL;
            size_t klen = 0;
            tinycc_kernel_image_info_t kinfo;
            memset(&kinfo, 0, sizeof(kinfo));
            int brc = tinycc_kernel_image_build(&res, &kar, &kimg, &klen, &kinfo);
            CHECK_EQ_U(brc, 0);
            if (brc == 0 && kimg != NULL) {
                CHECK_EQ_U(kinfo.entry, kar.entry);
                CHECK_EQ_U(kinfo.kernel_end_phys,
                           res.bss_addr + res.bss_len - 0xFFFFFFFF80000000ULL);
                CHECK(klen > 0 && klen < 1024UL * 1024);
                free(kimg);
            }
            tinycc_asm_result_free(&kar);
        }
    }
    tinycc_result_free(&res);

    test_tinycc_lexer_parser();
    test_tinycc_preprocessor();
    test_tinycc_capabilities_and_attributes();
    test_tinycc_address_spaces_and_intrinsics();
    test_tinycc_functions_and_abi();
    test_tinycc_stack_canaries();
    test_tinycc_errors_and_api();
    test_tinycc_elf_and_kernel_image();
    test_tinycc_review_regressions();
}
