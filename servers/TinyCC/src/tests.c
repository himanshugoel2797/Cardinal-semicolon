// Copyright (c) 2026 Himanshu Goel
// MIT License
//
// In-OS tests for TinyCC: compile C-subset programs on-device, execute the
// emitted native code (mapped into the kernel's executable vmalloc range) and
// validate the emitted ELF image with the real user_elf_load().

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <types.h>

#include "tinycc.h"
#include "tinycc_selfhost.h"
#include "tinycc_selfhost_generated.h"
#include "tinycc_kernel_generated.h"
#include "tinycc_kernel_image.h"
#include "tinycc_mini_asm.h"
#include "SysTest/test.h"
#include "SysTaskMgr/task.h"
#include "SysVirtualMemory/vmem.h"
#include "SysPhysicalMemory/phys_mem.h"
#include "SysTimer/timer.h"
#include "SysMP/mp.h"

extern int user_elf_load(cs_id task_id, void *elf, size_t elf_len,
                         void (**entry_point)(void *));

#define EXEC_REGION (64u * 1024u)
#define MAX_MAP_PAGES 64

typedef struct {
    uint64_t va;
    uintptr_t phys;
    bool used;
} map_rec_t;

static void unmap_recs(map_rec_t *recs, int n)
{
    for (int i = 0; i < n; i++) {
        if (!recs[i].used)
            continue;
        vmem_unmap(NULL, (intptr_t)recs[i].va, 4096);
        vmem_shootdown((intptr_t)recs[i].va, 4096, -1);
        physmem_free(recs[i].phys, 4096);
        recs[i].used = false;
    }
}

// Map [addr, addr+len) as kernel RWX pages and copy src there.
static int map_and_copy(map_rec_t *recs, int *nrec, uint64_t addr,
                        const uint8_t *src, size_t len)
{
    uint64_t start = addr & ~(uint64_t)4095;
    uint64_t end = (addr + len + 4095) & ~(uint64_t)4095;
    for (uint64_t va = start; va < end; va += 4096) {
        if (*nrec >= MAX_MAP_PAGES)
            return -1;
        uintptr_t phys = physmem_alloc(0, 0,
            physmem_alloc_flags_data | physmem_alloc_flags_zero, 4096);
        if (phys == PHYSMEM_NO_ALLOC)
            return -1;
        cs_error err = vmem_map(NULL, (intptr_t)va, (intptr_t)phys, 4096,
                                vmem_flags_kernel | vmem_flags_rw |
                                vmem_flags_exec | vmem_flags_cachewriteback, 0);
        if (err != CS_OK) {
            physmem_free(phys, 4096);
            return -1;
        }
        recs[*nrec].va = va;
        recs[*nrec].phys = phys;
        recs[*nrec].used = true;
        (*nrec)++;
    }
    if (len > 0 && src != NULL)
        memcpy((void *)(uintptr_t)addr, src, len);
    return 0;
}

// Compile src for kernel execution at a vmalloc base, call symbol with 0-2
// args, return its result. Returns 0 on success.
static int compile_and_call(const char *src, const char *sym, long a1, long a2,
                            long *out)
{
    intptr_t base = vmem_vmalloc(EXEC_REGION);
    tinycc_result_t res;
    if (tinycc_compile_at(src, (uint64_t)base, &res) != 0) {
        DEBUG_PRINT("[TinyCC] compile failed: ");
        DEBUG_PRINT(res.err);
        DEBUG_PRINT("\r\n");
        tinycc_result_free(&res);
        return -1;
    }
    uint64_t fn = 0;
    if (tinycc_find_symbol(&res, sym, &fn, NULL, NULL) != 0) {
        tinycc_result_free(&res);
        vmem_vfree(base, EXEC_REGION);
        return -1;
    }

    map_rec_t recs[MAX_MAP_PAGES];
    memset(recs, 0, sizeof(recs));
    int nrec = 0;
    int rc = -1;
    if (map_and_copy(recs, &nrec, res.text_addr, res.text, res.text_len) != 0)
        goto done;
    if (map_and_copy(recs, &nrec, res.data_addr, res.data, res.data_len) != 0)
        goto done;
    if (map_and_copy(recs, &nrec, res.bss_addr, NULL, res.bss_len) != 0)
        goto done;

    long (*f)(long, long) = (long (*)(long, long))(uintptr_t)fn;
    *out = f(a1, a2);
    rc = 0;

done:
    unmap_recs(recs, nrec);
    tinycc_result_free(&res);
    vmem_vfree(base, EXEC_REGION);
    return rc;
}

static void test_add_main(test_ctx_t *ctx)
{
    const char *src =
        "int add(int a, int b) { return a + b; }\n"
        "int main() { return add(40, 2); }\n";
    long r = -1;
    TEST_CHECK_EQ_U(ctx, compile_and_call(src, "main", 0, 0, &r), 0);
    TEST_CHECK_EQ_U(ctx, r, 42);
}

static void test_recursion_loop_globals(test_ctx_t *ctx)
{
    const char *src =
        "int g;\n"
        "int fib(int n) { if (n < 2) return n; return fib(n - 1) + fib(n - 2); }\n"
        "int sum(int n) { int s = 0; for (int i = 1; i <= n; i++) { s += i; } return s; }\n"
        "int main() { g = 7; return fib(10) + sum(10) + g; }\n";
    long r = -1;
    TEST_CHECK_EQ_U(ctx, compile_and_call(src, "main", 0, 0, &r), 0);
    TEST_CHECK_EQ_U(ctx, r, 55 + 55 + 7);
}

static void test_arrays_pointers_strings(test_ctx_t *ctx)
{
    const char *src =
        "char msg[] = \"cardinal\";\n"
        "int arr[4];\n"
        "int main() {\n"
        "  int i;\n"
        "  int s = 0;\n"
        "  for (i = 0; i < 4; i++) arr[i] = i * i;\n"
        "  for (i = 0; i < 4; i++) s += arr[i];\n"
        "  char *p = msg;\n"
        "  while (*p) { s += *p; p++; }\n"
        "  return s;\n"
        "}\n";
    long r = -1;
    TEST_CHECK_EQ_U(ctx, compile_and_call(src, "main", 0, 0, &r), 0);
    TEST_CHECK_EQ_U(ctx, r, 14 + 830);
}

static void test_control_flow_ops(test_ctx_t *ctx)
{
    const char *src =
        "int f(int x) {\n"
        "  int s = 0; int i = 0;\n"
        "  while (i < 10) {\n"
        "    i++;\n"
        "    if (i % 2 == 0) continue;\n"
        "    if (i > 7) break;\n"
        "    s += i;\n"
        "  }\n"
        "  int z = 0;\n"
        "  int t = (x > 0) ? x : -x;\n"
        "  int b = (1 << 4) + (255 >> 2) + (5 & 3) + (5 | 2) + (5 ^ 1);\n"
        "  int l = !0 + (z && f(1)) + (1 || f(1));\n"
        "  return s + t + b + l;\n"
        "}\n"
        "int main() { return f(-3); }\n";
    // s = 1+3+5+7 = 16; t=3; b=16+63+1+7+4=91; l=1+0+1=2 => 112
    long r = -1;
    TEST_CHECK_EQ_U(ctx, compile_and_call(src, "main", 0, 0, &r), 0);
    TEST_CHECK_EQ_U(ctx, r, 112);
}

static void test_increment_char_cast(test_ctx_t *ctx)
{
    const char *src =
        "char buf[8];\n"
        "int main() {\n"
        "  int i = 0;\n"
        "  char c = 'A';\n"
        "  buf[i++] = c;\n"
        "  buf[i++] = c + 1;\n"
        "  buf[i] = 0;\n"
        "  int n = 0; char *p = buf; while (*p) { n++; p++; }\n"
        "  int a = 5; int b = a++; int d = ++a;\n"
        "  return n + b + d + (buf[0] == 'A') + (buf[1] == 'B');\n"
        "}\n";
    // n=2, b=5, d=7, buf checks 1+1 => 16
    long r = -1;
    TEST_CHECK_EQ_U(ctx, compile_and_call(src, "main", 0, 0, &r), 0);
    TEST_CHECK_EQ_U(ctx, (uint64_t)r, 16);
}

static void test_elf_loader_accepts_image(test_ctx_t *ctx)
{
    const char *src =
        "int val = 123;\n"
        "char s[] = \"hi\";\n"
        "int main() { return val + s[0]; }\n";
    tinycc_result_t res;
    TEST_CHECK_EQ_U(ctx, tinycc_compile(src, &res), 0);
    if (res.elf == NULL) {
        tinycc_result_free(&res);
        return;
    }
    TEST_CHECK(ctx, res.entry != 0);
    TEST_CHECK_EQ_U(ctx, res.elf[0], 0x7F);
    TEST_CHECK_EQ_U(ctx, res.elf[1], 'E');

    cs_id tid = 0;
    cs_error err = task_create_kernel("tinycc_elf", task_permissions_none, &tid);
    TEST_CHECK_EQ_U(ctx, err, CS_OK);
    if (err == CS_OK) {
        void (*entry)(void *) = NULL;
        int lr = user_elf_load(tid, res.elf, res.elf_len, &entry);
        TEST_CHECK_EQ_U(ctx, lr, 0);
        TEST_CHECK_EQ_U(ctx, (uint64_t)(uintptr_t)entry, res.entry);
        task_end_kernel(tid);
    }
    tinycc_result_free(&res);
}

static void test_structs_typedefs_enums_switch(test_ctx_t *ctx)
{
    const char *src =
        "typedef struct Point { int x; int y; } Point;\n"
        "struct Node { int val; struct Node *next; };\n"
        "struct Triple { int a; int b; int c; };\n"
        "enum Color { RED, GREEN = 5, BLUE, SHIFTED = (1 << 3) };\n"
        "int classify(int v) {\n"
        "  switch (v) {\n"
        "    case 0: return 10;\n"
        "    case 1:\n"
        "    case 2: return 20;\n"
        "    default: return 30;\n"
        "  }\n"
        "}\n"
        "int main() {\n"
        "  Point p; p.x = 3; p.y = 4;\n"
        "  Point *pp = &p;\n"
        "  struct Node n1; struct Node n2;\n"
        "  n1.val = 7; n1.next = &n2; n2.val = 35; n2.next = 0;\n"
        "  int s = pp->x + pp->y + n1.next->val;\n"
        "  s += classify(0) + classify(2) + classify(9);\n"
        "  s += GREEN + BLUE + SHIFTED + RED;\n"
        "  struct Triple arr[3];\n"
        "  arr[0].a = 1; arr[1].b = 2; arr[2].c = 12;\n"
        "  s += arr[2].c + arr[1].b + arr[0].a;\n"
        "  Point q; q = *pp; s += q.x + q.y;\n"
        "  int k = 0; do { k++; } while (k < 3); s += k;\n"
        "  long long ll = 10; s += (int)ll;\n"
        "  unsigned int u = 4; s += u;\n"
        "  s += __builtin_offsetof(struct Node, next);\n"
        "  s += __builtin_expect(1, 1);\n"
        "  return s;\n"
        "}\n";
    // 7 + 35 + 10 + 20 + 30 + 5 + 6 + 8 + 0 + 12 + 2 + 1 = 136
    // + 7 (struct copy) + 3 (do/while) + 10 (long long) + 4 (unsigned) = 160
    // + 8 (offsetof next) + 1 (expect) = 169
    long r = -1;
    TEST_CHECK_EQ_U(ctx, compile_and_call(src, "main", 0, 0, &r), 0);
    TEST_CHECK_EQ_U(ctx, r, 169);
}

static void test_function_pointers(test_ctx_t *ctx)
{
    const char *src =
        "typedef int (*binop)(int, int);\n"
        "int add2(int a, int b) { return a + b; }\n"
        "int mul2(int a, int b) { return a * b; }\n"
        "int apply(binop f, int a, int b) { return f(a, b); }\n"
        "int apply2(int (*f)(int, int), int a, int b) { return f(a, b); }\n"
        "binop gop = add2;\n"
        "int main() {\n"
        "  binop op = add2;\n"
        "  int r = op(3, 4);\n"
        "  op = mul2;\n"
        "  r += apply(op, 5, 6);\n"
        "  r += apply2(add2, 10, 20);\n"
        "  r += gop(2, 3);\n"
        "  return r;\n"
        "}\n";
    // 7 + 30 + 30 + 5 = 72
    long r = -1;
    TEST_CHECK_EQ_U(ctx, compile_and_call(src, "main", 0, 0, &r), 0);
    TEST_CHECK_EQ_U(ctx, r, 72);
}

static void test_initializer_lists(test_ctx_t *ctx)
{
    const char *src =
        "typedef struct P { int x; int y; } P;\n"
        "int garr[3] = {7, 8, 9};\n"
        "P gp = {11, 12};\n"
        "char gs[] = \"ok\";\n"
        "char *gnames[2] = {\"one\", \"two\"};\n"
        "int main() {\n"
        "  int a[4] = {10, 20, 30, 40};\n"
        "  P p = {5, 6};\n"
        "  int m[2][3] = {{1, 2, 3}, {4, 5, 6}};\n"
        "  int s = 0;\n"
        "  for (int i = 0; i < 4; i++) s += a[i];\n"
        "  s += p.x + p.y;\n"
        "  s += garr[0] + garr[1] + garr[2];\n"
        "  s += gp.x + gp.y;\n"
        "  s += gs[0] + gs[1];\n"
        "  s += gnames[0][0] + gnames[1][0];\n"
        "  s += m[1][2] + m[0][1];\n"
        "  return s;\n"
        "}\n";
    // 100 + 11 + 24 + 23 + 218 + 227 + 8 = 611
    long r = -1;
    TEST_CHECK_EQ_U(ctx, compile_and_call(src, "main", 0, 0, &r), 0);
    TEST_CHECK_EQ_U(ctx, r, 611);
}

static void test_preprocessor(test_ctx_t *ctx)
{
    const char *src =
        "#define N 10\n"
        "#define M (N + 5)\n"
        "#define FLAG 1\n"
        "int main() {\n"
        "  int a[N];\n"
        "  int s = 0;\n"
        "  for (int i = 0; i < N; i++) a[i] = i;\n"
        "  s = a[N - 1] + M + FLAG;\n"
        "  return s;\n"
        "}\n";
    // 9 + 15 + 1 = 25
    long r = -1;
    TEST_CHECK_EQ_U(ctx, compile_and_call(src, "main", 0, 0, &r), 0);
    TEST_CHECK_EQ_U(ctx, r, 25);

    const char *redef =
        "#define X 4\n"
        "#define X 8\n"
        "int main() { return X; }\n";
    TEST_CHECK_EQ_U(ctx, compile_and_call(redef, "main", 0, 0, &r), 0);
    TEST_CHECK_EQ_U(ctx, r, 8);

    const char *str =
        "#define N 10\n"
        "char *s = \"N\";\n"
        "int main() { return s[0]; }\n";
    TEST_CHECK_EQ_U(ctx, compile_and_call(str, "main", 0, 0, &r), 0);
    TEST_CHECK_EQ_U(ctx, r, 'N');

    const char *cond =
        "#define A 1\n"
        "#ifdef A\n"
        "#define V 10\n"
        "#else\n"
        "#define V 20\n"
        "#endif\n"
        "#ifndef B\n"
        "#define W 5\n"
        "#endif\n"
        "#if 0\n"
        "#define V 999\n"
        "#endif\n"
        "int main() { return V + W; }\n";
    TEST_CHECK_EQ_U(ctx, compile_and_call(cond, "main", 0, 0, &r), 0);
    TEST_CHECK_EQ_U(ctx, r, 15);

    const char *elifsrc =
        "#if 0\n"
        "#define V 999\n"
        "#elif 1\n"
        "#define V 7\n"
        "#else\n"
        "#define V 888\n"
        "#endif\n"
        "int main() { return V; }\n";
    TEST_CHECK_EQ_U(ctx, compile_and_call(elifsrc, "main", 0, 0, &r), 0);
    TEST_CHECK_EQ_U(ctx, r, 7);

    const char *ifexpr =
        "#define A 1\n"
        "#if defined(A) && (A == 1)\n"
        "#define Q 3\n"
        "#elif 1\n"
        "#define Q 4\n"
        "#endif\n"
        "#if !defined(B) && ((1 << 2) == 4)\n"
        "#define R 5\n"
        "#else\n"
        "#define R 6\n"
        "#endif\n"
        "int main() { return Q + R; }\n";
    TEST_CHECK_EQ_U(ctx, compile_and_call(ifexpr, "main", 0, 0, &r), 0);
    TEST_CHECK_EQ_U(ctx, r, 8);

    const char *ifchar =
        "#if 'A' == 65 && '\\n' == 10\n"
        "#define CH 1\n"
        "#endif\n"
        "int main() { return CH; }\n";
    TEST_CHECK_EQ_U(ctx, compile_and_call(ifchar, "main", 0, 0, &r), 0);
    TEST_CHECK_EQ_U(ctx, r, 1);

    const char *fmacro =
        "#define ADD(a, b) ((a) + (b))\n"
        "#define SQ(x) ((x) * (x))\n"
        "#define APPLY(f, x) f(x)\n"
        "#define N 3\n"
        "int main() { return ADD(SQ(N), APPLY(SQ, ADD(2, 4))); }\n";
    // SQ(3)=9, ADD(2,4)=6, SQ(6)=36, ADD(9,36)=45
    TEST_CHECK_EQ_U(ctx, compile_and_call(fmacro, "main", 0, 0, &r), 0);
    TEST_CHECK_EQ_U(ctx, r, 45);

    const char *vmacro =
        "#define APPLY2(f, a, ...) f(a, __VA_ARGS__)\n"
        "#define FIRST(...) __VA_ARGS__\n"
        "#define PICK(x, ...) (x)\n"
        "int add2(int a, int b) { return a + b; }\n"
        "int add3(int a, int b, int c) { return a + b + c; }\n"
        "int main() {\n"
        "  int r = APPLY2(add2, 2, 3) + APPLY2(add3, 1, 2, 3);\n"
        "  r += FIRST(4 + 5) + PICK(7);\n"
        "  return r;\n"
        "}\n";
    // 5 + 6 + 9 + 7 = 27
    TEST_CHECK_EQ_U(ctx, compile_and_call(vmacro, "main", 0, 0, &r), 0);
    TEST_CHECK_EQ_U(ctx, r, 27);

    const char *linefile =
        "#define LINE __LINE__\n"
        "int main() { int a = __LINE__; int b = LINE; return a + b + (__FILE__[0] == 0 ? 1 : 0); }\n";
    // line 2 + line 2 + empty __FILE__[0]==0 -> 5
    TEST_CHECK_EQ_U(ctx, compile_and_call(linefile, "main", 0, 0, &r), 0);
    TEST_CHECK_EQ_U(ctx, r, 5);

    const char *linedir =
        "#line 100\n"
        "int main() { return __LINE__ == 100 ? 1 : 0; }\n";
    TEST_CHECK_EQ_U(ctx, compile_and_call(linedir, "main", 0, 0, &r), 0);
    TEST_CHECK_EQ_U(ctx, r, 1);

    const char *strmacro =
        "#define STR(x) #x\n"
        "int main() {\n"
        "  char *a = STR(hello);\n"
        "  char *b = STR(42);\n"
        "  char *c = STR(a + b);\n"
        "  return a[0] + b[0] + c[0];\n"
        "}\n";
    // 'h' (104) + '4' (52) + 'a' (97) = 253
    TEST_CHECK_EQ_U(ctx, compile_and_call(strmacro, "main", 0, 0, &r), 0);
    TEST_CHECK_EQ_U(ctx, r, 253);

    const char *paste =
        "#define CAT(a, b) a ## b\n"
        "int main() { int foobar = 7; return CAT(foo, bar) + CAT(1, 2); }\n";
    TEST_CHECK_EQ_U(ctx, compile_and_call(paste, "main", 0, 0, &r), 0);
    TEST_CHECK_EQ_U(ctx, r, 19);

    const char *noninvoke =
        "#define F(x) ((x) + 1)\n"
        "int main() { int F = 5; return F; }\n";
    TEST_CHECK_EQ_U(ctx, compile_and_call(noninvoke, "main", 0, 0, &r), 0);
    TEST_CHECK_EQ_U(ctx, r, 5);

    const char *asserts =
        "#if 0\n"
        "#error not active\n"
        "#endif\n"
        "#pragma once\n"
        "_Static_assert(sizeof(int) == 4, \"int size\");\n"
        "int main() { _Static_assert(1, \"ok\"); return 0; }\n";
    TEST_CHECK_EQ_U(ctx, compile_and_call(asserts, "main", 0, 0, &r), 0);
    TEST_CHECK_EQ_U(ctx, r, 0);

    tinycc_result_t res;
    TEST_CHECK(ctx, tinycc_compile("_Static_assert(0, \"bad\"); int main(){return 0;}", &res) != 0);
    tinycc_result_free(&res);
    TEST_CHECK(ctx, tinycc_compile("#error boom\nint main(){return 0;}", &res) != 0);
    tinycc_result_free(&res);
    TEST_CHECK(ctx, tinycc_compile("#define N 4\n#undef N\nint main() { return N; }\n", &res) != 0);
    tinycc_result_free(&res);
    TEST_CHECK(ctx, tinycc_compile("#include <x.h>\nint main(){return 0;}", &res) != 0);
    tinycc_result_free(&res);
    TEST_CHECK(ctx, tinycc_compile("#ifdef X\nint main(){return 0;}\n", &res) != 0);
    tinycc_result_free(&res);
}

static void test_static_locals(test_ctx_t *ctx)
{
    const char *src =
        "int counter() { static int n = 0; n++; return n; }\n"
        "int arrsum() { static int a[2] = {5, 7}; a[0]++; return a[0] + a[1]; }\n"
        "int main() {\n"
        "  int r = counter() * 100 + counter() * 10 + counter();\n"
        "  r += arrsum();\n"
        "  return r;\n"
        "}\n";
    // counter: 1*100 + 2*10 + 3 = 123; arrsum: (5+1)+7 = 13 => 136
    long r = -1;
    TEST_CHECK_EQ_U(ctx, compile_and_call(src, "main", 0, 0, &r), 0);
    TEST_CHECK_EQ_U(ctx, r, 136);
}

static void test_goto_labels(test_ctx_t *ctx)
{
    const char *src =
        "int main() {\n"
        "  int i = 0; int s = 0;\n"
        "again:\n"
        "  if (i >= 5) goto done;\n"
        "  s += i; i++;\n"
        "  goto again;\n"
        "done:\n"
        "  return s;\n"
        "}\n";
    // 0 + 1 + 2 + 3 + 4 = 10
    long r = -1;
    TEST_CHECK_EQ_U(ctx, compile_and_call(src, "main", 0, 0, &r), 0);
    TEST_CHECK_EQ_U(ctx, r, 10);

    tinycc_result_t res;
    TEST_CHECK(ctx, tinycc_compile("int main() { goto missing; }", &res) != 0);
    tinycc_result_free(&res);
}

static const char *test_include_cb(void *ctx, const char *name, int is_angle, size_t *len)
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
            "int helper(int x) { return x + BASE; }\n";
        *len = sizeof(more) - 1;
        return more;
    }
    if (strcmp(name, "once.h") == 0) {
        static const char once[] =
            "#pragma once\n"
            "int once_fn(void) { return 5; }\n";
        *len = sizeof(once) - 1;
        return once;
    }
    return NULL;
}

static void test_includes(test_ctx_t *ctx)
{
    const char *src =
        "#include \"defs.h\"\n"
        "#include <more.h>\n"
        "int main() { return helper(MUL(2, 3)); }\n";
    // helper(6) = 6 + 10 = 16
    tinycc_result_t res;
    TEST_CHECK_EQ_U(ctx, tinycc_compile_ex(src, 0x400000ULL, test_include_cb, NULL, &res), 0);
    tinycc_result_free(&res);

    // Execute it in-kernel too (needs a vmalloc base; include callback works
    // with tinycc_compile_ex at any base).
    intptr_t base = vmem_vmalloc(EXEC_REGION);
    TEST_CHECK_EQ_U(ctx, tinycc_compile_ex(src, (uint64_t)base, test_include_cb, NULL, &res), 0);
    if (res.elf != NULL) {
        uint64_t fn = 0;
        TEST_CHECK_EQ_U(ctx, tinycc_find_symbol(&res, "main", &fn, NULL, NULL), 0);
        map_rec_t recs[MAX_MAP_PAGES];
        memset(recs, 0, sizeof(recs));
        int nrec = 0;
        int mr = map_and_copy(recs, &nrec, res.text_addr, res.text, res.text_len);
        if (mr == 0)
            mr = map_and_copy(recs, &nrec, res.data_addr, res.data, res.data_len);
        if (mr == 0)
            mr = map_and_copy(recs, &nrec, res.bss_addr, NULL, res.bss_len);
        if (mr == 0) {
            long (*f)(long, long) = (long (*)(long, long))(uintptr_t)fn;
            TEST_CHECK_EQ_U(ctx, f(0, 0), 16);
        } else {
            TEST_CHECK(ctx, false);
        }
        unmap_recs(recs, nrec);
    }
    tinycc_result_free(&res);
    vmem_vfree(base, EXEC_REGION);

    TEST_CHECK(ctx, tinycc_compile_ex("#include \"missing.h\"\nint main(){return 0;}\n",
                                      0x400000ULL, test_include_cb, NULL, &res) != 0);
    tinycc_result_free(&res);

    const char *inactive =
        "#if 0\n"
        "#include \"missing.h\"\n"
        "#endif\n"
        "int main() { return 7; }\n";
    TEST_CHECK_EQ_U(ctx, tinycc_compile_ex(inactive, 0x400000ULL, test_include_cb, NULL, &res), 0);
    tinycc_result_free(&res);

    const char *active =
        "#define USE_H 1\n"
        "#ifdef USE_H\n"
        "#include \"defs.h\"\n"
        "#endif\n"
        "int main() { return BASE; }\n";
    intptr_t b2 = vmem_vmalloc(EXEC_REGION);
    TEST_CHECK_EQ_U(ctx, tinycc_compile_ex(active, (uint64_t)b2, test_include_cb, NULL, &res), 0);
    if (res.elf != NULL) {
        uint64_t fn = 0;
        TEST_CHECK_EQ_U(ctx, tinycc_find_symbol(&res, "main", &fn, NULL, NULL), 0);
        map_rec_t recs[MAX_MAP_PAGES];
        memset(recs, 0, sizeof(recs));
        int nrec = 0;
        int mr = map_and_copy(recs, &nrec, res.text_addr, res.text, res.text_len);
        if (mr == 0)
            mr = map_and_copy(recs, &nrec, res.data_addr, res.data, res.data_len);
        if (mr == 0)
            mr = map_and_copy(recs, &nrec, res.bss_addr, NULL, res.bss_len);
        if (mr == 0) {
            long (*f)(long, long) = (long (*)(long, long))(uintptr_t)fn;
            TEST_CHECK_EQ_U(ctx, f(0, 0), 10);
        } else {
            TEST_CHECK(ctx, false);
        }
        unmap_recs(recs, nrec);
    }
    tinycc_result_free(&res);
    vmem_vfree(b2, EXEC_REGION);

    const char *once_src =
        "#include \"once.h\"\n"
        "#include \"once.h\"\n"
        "int main() { return once_fn(); }\n";
    TEST_CHECK_EQ_U(ctx, tinycc_compile_ex(once_src, 0x400000ULL, test_include_cb, NULL, &res), 0);
    tinycc_result_free(&res);
}

static void test_unsigned_semantics(test_ctx_t *ctx)
{
    const char *src =
        "int main() {\n"
        "  unsigned int a = 4000000000;\n"
        "  int s = -1;\n"
        "  int r = 0;\n"
        "  if ((unsigned int)s > 5) r += 1;\n"
        "  if (a / 1000000 == 4000) r += 2;\n"
        "  if ((a >> 24) == 238) r += 4;\n"
        "  if ((unsigned char)300 == 44) r += 8;\n"
        "  if (((unsigned int)-1 >> 1) == 2147483647) r += 16;\n"
        "  return r;\n"
        "}\n";
    // 1 + 2 + 4 + 8 + 16 = 31
    long r = -1;
    TEST_CHECK_EQ_U(ctx, compile_and_call(src, "main", 0, 0, &r), 0);
    TEST_CHECK_EQ_U(ctx, r, 31);
}

static void test_short_types(test_ctx_t *ctx)
{
    const char *src =
        "int main() {\n"
        "  short sh = -2;\n"
        "  unsigned short ush = 65535;\n"
        "  int r = 0;\n"
        "  if (sh == -2) r += 1;\n"
        "  if (ush == 65535) r += 2;\n"
        "  if (sizeof(short) == 2) r += 4;\n"
        "  if (ush > 5) r += 8;\n"
        "  if ((short)70000 == 4464) r += 16;\n"
        "  return r;\n"
        "}\n";
    // 1 + 2 + 4 + 8 + 16 = 31
    long r = -1;
    TEST_CHECK_EQ_U(ctx, compile_and_call(src, "main", 0, 0, &r), 0);
    TEST_CHECK_EQ_U(ctx, r, 31);
}

static void test_many_args(test_ctx_t *ctx)
{
    const char *src =
        "int sum8(int a, int b, int c, int d, int e, int f, int g, int h) {\n"
        "  return a + 2*b + 3*c + 4*d + 5*e + 6*f + 7*g + 8*h;\n"
        "}\n"
        "typedef int (*sum8_fn)(int,int,int,int,int,int,int,int);\n"
        "int main() {\n"
        "  int r = sum8(1, 1, 1, 1, 1, 1, 1, 1);\n"
        "  sum8_fn fp = sum8;\n"
        "  r += fp(1, 2, 0, 0, 0, 0, 0, 0);\n"
        "  return r;\n"
        "}\n";
    // sum8(1..1)=36; fp(1,2,0..)=1+4=5 => 41
    long r = -1;
    TEST_CHECK_EQ_U(ctx, compile_and_call(src, "main", 0, 0, &r), 0);
    TEST_CHECK_EQ_U(ctx, r, 41);
}

static void test_prototypes_and_string_concat(test_ctx_t *ctx)
{
    const char *src =
        "int add(int, int);\n"
        "int add(int a, int b) { return a + b; }\n"
        "int main() {\n"
        "  char *s = \"car\" \"dinal\";\n"
        "  return add(20, 22) + (s[0] == 'c' ? 1 : 0);\n"
        "}\n";
    // 42 + 1 = 43
    long r = -1;
    TEST_CHECK_EQ_U(ctx, compile_and_call(src, "main", 0, 0, &r), 0);
    TEST_CHECK_EQ_U(ctx, r, 43);
}

static void test_bitfields(test_ctx_t *ctx)
{
    const char *src =
        "struct Flags {\n"
        "  unsigned int a : 3;\n"
        "  unsigned int b : 5;\n"
        "  unsigned int c : 1;\n"
        "  int d : 4;\n"
        "  int e;\n"
        "};\n"
        "struct Flags gf = {5, 17, 1, -3, 9};\n"
        "int main() {\n"
        "  struct Flags f;\n"
        "  f.a = 5; f.b = 17; f.c = 1; f.d = -3; f.e = 9;\n"
        "  int r = f.a + f.b * 10 + f.c * 100 + (f.d == -3 ? 1000 : 0);\n"
        "  f.a = 7; f.a += 1; r += f.a + f.b;\n" // wraps to 0, b remains 17 -> +17
        "  f.a = 7; r += f.a++ + f.a;\n"        // postfix old 7 + new 0 -> +7
        "  f.a = 6; r += ++f.a;\n"              // +7
        "  r += f.e * 10000;\n"
        "  r += gf.a + gf.b * 10 + gf.c * 100 + (gf.d == -3 ? 1000 : 0);\n"
        "  r += gf.e * 10000;\n"
        "  return r;\n"
        "}\n";
    // 1275 + 17 + 7 + 7 = 1306; +90000=91306; +91275=182581
    long r = -1;
    TEST_CHECK_EQ_U(ctx, compile_and_call(src, "main", 0, 0, &r), 0);
    TEST_CHECK_EQ_U(ctx, r, 182581);
}

static void test_designated_initializers(test_ctx_t *ctx)
{
    const char *src =
        "struct D { int a; int b; int c; };\n"
        "struct D gd = { .c = 30, .a = 10 };\n"
        "int garr[5] = { [2] = 22, [4] = 44 };\n"
        "int main() {\n"
        "  struct D d = { .b = 2, .a = 1 };\n"
        "  int a[4] = { [1] = 11, [3] = 33 };\n"
        "  return gd.a + gd.b + gd.c + garr[0] + garr[2] + garr[4]\n"
        "       + d.a + d.b + d.c + a[0] + a[1] + a[2] + a[3];\n"
        "}\n";
    // 40 + 66 + 3 + 44 = 153
    long r = -1;
    TEST_CHECK_EQ_U(ctx, compile_and_call(src, "main", 0, 0, &r), 0);
    TEST_CHECK_EQ_U(ctx, r, 153);
}

static void test_qualifiers_attributes(test_ctx_t *ctx)
{
    const char *src =
        "int __attribute__((unused)) add(int *restrict a, int *restrict b) {\n"
        "  return *a + *b;\n"
        "}\n"
        "int g __attribute__((aligned(8))) = 7;\n"
        "int main() {\n"
        "  int x = 20, y = 22;\n"
        "  typeof(int) z = 3;\n"
        "  _Alignas(16) int w = 4;\n"
        "  return add(&x, &y) + g + _Alignof(int) + z + w;\n"
        "}\n";
    // 42 + 7 + 4 + 3 + 4 = 60
    long r = -1;
    TEST_CHECK_EQ_U(ctx, compile_and_call(src, "main", 0, 0, &r), 0);
    TEST_CHECK_EQ_U(ctx, r, 60);
}

static void test_forward_structs(test_ctx_t *ctx)
{
    const char *src =
        "struct B;\n"
        "struct A { struct B *b; int x; };\n"
        "struct B { struct A *a; int y; };\n"
        "int main() {\n"
        "  struct A a; struct B b;\n"
        "  a.x = 3; a.b = &b; b.y = 4; b.a = &a;\n"
        "  return a.x + a.b->y + b.a->x;\n"
        "}\n";
    // 3 + 4 + 3 = 10
    long r = -1;
    TEST_CHECK_EQ_U(ctx, compile_and_call(src, "main", 0, 0, &r), 0);
    TEST_CHECK_EQ_U(ctx, r, 10);
}

static void test_unions(test_ctx_t *ctx)
{
    const char *src =
        "union U { int i; char c[4]; };\n"
        "union U gu = { .i = 0x01020304 };\n"
        "int main() {\n"
        "  union U u;\n"
        "  u.i = 0x01020304;\n"
        "  int s = 0;\n"
        "  for (int k = 0; k < 4; k++) s += u.c[k];\n"
        "  return s + gu.c[0] + sizeof(union U);\n"
        "}\n";
    // little-endian bytes 4+3+2+1 = 10, global c[0]=4, size=4 => 18
    long r = -1;
    TEST_CHECK_EQ_U(ctx, compile_and_call(src, "main", 0, 0, &r), 0);
    TEST_CHECK_EQ_U(ctx, r, 18);
}

static void test_language_edge_cases(test_ctx_t *ctx)
{
    const char *src =
        "int g;\n"
        "int bump(void) { g++; return g; }\n"
        "int sum_array(int *a, int n) { int s = 0; for (int i = 0; i < n; i++) s += a[i]; return s; }\n"
        "int main() {\n"
        "  int x = 0;\n"
        "  int r = (0 && (x = 1)) + (1 || (x = 2));\n"
        "  r += (x = 3, x + 1);\n"
        "  int a[5]; for (int i = 0; i < 5; i++) a[i] = i;\n"
        "  int *p = &a[1]; int *q = &a[4];\n"
        "  r += (int)(q - p);\n"
        "  r += sum_array(a + 1, 3);\n"
        "  r += (0 && bump()) + (1 || bump());\n"
        "  r += (g == 0 ? 0 : 100);\n"
        "  int sw = 0;\n"
        "  for (int i = 0; i < 5; i++) {\n"
        "    switch (i) { case 0: continue; case 2: break; default: sw += i; }\n"
        "  }\n"
        "  r += sw;\n"
        "  return r;\n"
        "}\n";
    // 1 + 4 + 3 + 6 + 1 + 0 + 8 = 23
    long r = -1;
    TEST_CHECK_EQ_U(ctx, compile_and_call(src, "main", 0, 0, &r), 0);
    TEST_CHECK_EQ_U(ctx, r, 23);
}

static void test_bool_type(test_ctx_t *ctx)
{
    const char *src =
        "_Bool gb = 7;\n"
        "int main() {\n"
        "  _Bool b = 5; _Bool c = 0;\n"
        "  b = 2; c = 9;\n"
        "  int r = b + c + gb;\n"
        "  _Bool d = (int)16; r += d;\n"
        "  _Bool e = (_Bool)0; r += e;\n"
        "  r += sizeof(_Bool);\n"
        "  return r;\n"
        "}\n";
    // 1 + 1 + 1 + 1 + 0 + 1 = 5
    long r = -1;
    TEST_CHECK_EQ_U(ctx, compile_and_call(src, "main", 0, 0, &r), 0);
    TEST_CHECK_EQ_U(ctx, r, 5);
}

static void test_packed_structs(test_ctx_t *ctx)
{
    const char *src =
        "struct __attribute__((packed)) P { char c; int i; short s; };\n"
        "struct Q { char c; int i; } __attribute__((packed));\n"
        "int main() {\n"
        "  return sizeof(struct P) + sizeof(struct Q)\n"
        "       + __builtin_offsetof(struct P, i)\n"
        "       + __builtin_offsetof(struct Q, i);\n"
        "}\n";
    // P size 7, Q size 5, offsets 1 + 1 = 14
    long r = -1;
    TEST_CHECK_EQ_U(ctx, compile_and_call(src, "main", 0, 0, &r), 0);
    TEST_CHECK_EQ_U(ctx, r, 14);
}

static void test_flexible_array_member(test_ctx_t *ctx)
{
    const char *src =
        "struct Flex { int n; char data[]; };\n"
        "int main() {\n"
        "  char buf[16];\n"
        "  struct Flex *f = (struct Flex *)buf;\n"
        "  f->n = 3; f->data[0] = 'A';\n"
        "  return sizeof(struct Flex) + f->data[0]\n"
        "       + __builtin_offsetof(struct Flex, data);\n"
        "}\n";
    // sizeof=4, 'A'=65, offsetof(data)=4 -> 73
    long r = -1;
    TEST_CHECK_EQ_U(ctx, compile_and_call(src, "main", 0, 0, &r), 0);
    TEST_CHECK_EQ_U(ctx, r, 73);
}

static void test_generic_selection(test_ctx_t *ctx)
{
    const char *src =
        "#define TYPE_ID(x) _Generic((x), int: 1, char: 2, long: 3, default: 4)\n"
        "int main() {\n"
        "  int i = 0; char c = 0; long l = 0; short s = 0;\n"
        "  return TYPE_ID(i) + TYPE_ID(c) * 10 + TYPE_ID(l) * 100 + TYPE_ID(s) * 1000;\n"
        "}\n";
    // 1 + 20 + 300 + 4000 = 4321
    long r = -1;
    TEST_CHECK_EQ_U(ctx, compile_and_call(src, "main", 0, 0, &r), 0);
    TEST_CHECK_EQ_U(ctx, r, 4321);
}

// End-to-end ring-3 test: compile a user ELF on-device, load it into a real
// user task, start it, and verify it wrote a result into a page mapped into
// that task's address space (proves the generated ELF executes as user code).
static void test_user_task_executes_compiled_elf(test_ctx_t *ctx)
{
    const char *src =
        "typedef struct Acc { long sum; int count; } Acc;\n"
        "char msg[] = \"TINYCC-RING3-OK\\n\";\n"
        "long *out = (long *)0x2000000;\n"
        "int is_prime(int n) {\n"
        "  if (n < 2) return 0;\n"
        "  for (int i = 2; i * i <= n; i++) { if (n % i == 0) return 0; }\n"
        "  return 1;\n"
        "}\n"
        "int main() {\n"
        "  Acc a; a.sum = 0; a.count = 0;\n"
        "  for (int n = 2; n < 100; n++) {\n"
        "    if (is_prime(n)) { a.sum += n; a.count++; }\n"
        "  }\n"
        "  long wr = __syscall(9, msg, 16);\n"
        "  switch (a.count) {\n"
        "    case 25: *out = a.sum + (wr == 0 ? 0 : 100000); break;\n"
        "    default: *out = -1; break;\n"
        "  }\n"
        "  while (1) { }\n"
        "  return 0;\n"
        "}\n";
    tinycc_result_t res;
    TEST_CHECK_EQ_U(ctx, tinycc_compile(src, &res), 0);
    if (res.elf == NULL) {
        tinycc_result_free(&res);
        return;
    }

    cs_id tid = 0;
    cs_error err = task_create_kernel("tinycc_user_run", task_permissions_none, &tid);
    TEST_CHECK_EQ_U(ctx, err, CS_OK);
    if (err == CS_OK) {
        cs_id shmid = 0;
        err = task_map(tid, NULL, (intptr_t)0x2000000, 4096, task_map_none,
                       task_map_perm_writeonly, task_map_perm_writeonly, 0, &shmid);
        TEST_CHECK_EQ_U(ctx, err, CS_OK);

        void (*entry)(void *) = NULL;
        TEST_CHECK_EQ_U(ctx, user_elf_load(tid, res.elf, res.elf_len, &entry), 0);
        TEST_CHECK_EQ_U(ctx, task_start_kernel(tid, (void *)entry, NULL), CS_OK);

        intptr_t phys = 0;
        uint64_t *alias = NULL;
        if (task_virttophys(tid, (intptr_t)0x2000000, &phys) == CS_OK) {
            intptr_t kv = vmem_phystovirt(phys, 4096, vmem_flags_cachewriteback);
            alias = (uint64_t *)(uintptr_t)kv;
        }
        TEST_CHECK(ctx, alias != NULL);
        if (alias != NULL) {
            *alias = 0;
            timer_timeout_t to;
            timer_timeout_start(&to, SEC(2));
            while (*alias != 1060 && !timer_timeout_expired(&to))
                task_yield();
            if (*alias != 1060) {
                char nb[32];
                DEBUG_PRINT("[TinyCC] user result=");
                DEBUG_PRINT(ltoa((long long)*alias, nb, 10));
                DEBUG_PRINT("\r\n");
            }
            TEST_CHECK_EQ_U(ctx, *alias, 1060);
        }
        task_end_kernel(tid);
    }
    tinycc_result_free(&res);
}


static void test_naked_and_cap_dialect(test_ctx_t *ctx)
{
    const char *naked_src =
        "__attribute__((naked)) int naked_ret(void) { return 42; }\n"
        "int main(void) { return naked_ret(); }\n";
    long r = -1;
    TEST_CHECK_EQ_U(ctx, compile_and_call(naked_src, "main", 0, 0, &r), 0);
    TEST_CHECK_EQ_U(ctx, r, 42);

    const char *cap_src =
        "typedef unsigned long uint64_t;\n"
        "typedef __cap uint64_t cap_t;\n"
        "#define CAP_INVALID ((cap_t)0)\n"
        "cap_t pass(cap_t c) { return c; }\n"
        "int main(void) {\n"
        "  cap_t c = CAP_INVALID;\n"
        "  int ok = (c == CAP_INVALID) ? 1 : 0;\n"
        "  c = pass(((cap_t)7));\n"
        "  if (c != CAP_INVALID) ok += 2;\n"
        "  if ((uint64_t)c == 7) ok += 4;\n"
        "  return ok;\n"
        "}\n";
    r = -1;
    TEST_CHECK_EQ_U(ctx, compile_and_call(cap_src, "main", 0, 0, &r), 0);
    TEST_CHECK_EQ_U(ctx, r, 7);

    const char *canary_src =
        "int work(void) {\n"
        "  char buf[16];\n"
        "  for (int i = 0; i < 16; i++) buf[i] = (char)(i + 1);\n"
        "  int sum = 0;\n"
        "  for (int i = 0; i < 16; i++) sum += buf[i];\n"
        "  return sum;\n"
        "}\n"
        "int main(void) { return work(); }\n";
    r = -1;
    TEST_CHECK_EQ_U(ctx, compile_and_call(canary_src, "main", 0, 0, &r), 0);
    TEST_CHECK_EQ_U(ctx, r, 136); // 1+...+16

    tinycc_result_t res;
    TEST_CHECK(ctx, tinycc_compile("int f(__user int *p) { return *p; }\n"
                                   "int main(void) { return 0; }\n", &res) != 0);
    tinycc_result_free(&res);
}

static void test_atomics_and_mmio(test_ctx_t *ctx)
{
    const char *src =
        "long ga;\n"
        "int gi;\n"
        "unsigned char gc;\n"
        "unsigned short gs;\n"
        "int main(void) {\n"
        "  int ok = 0;\n"
        "  if (__atomic_load_n(&ga, __ATOMIC_RELAXED) == 0) ok += 1;\n"
        "  __atomic_store_n(&ga, 10, __ATOMIC_RELEASE);\n"
        "  if (__atomic_load_n(&ga, __ATOMIC_ACQUIRE) == 10) ok += 2;\n"
        "  if (__atomic_fetch_add(&ga, 5, __ATOMIC_SEQ_CST) == 10 && ga == 15) ok += 4;\n"
        "  if (__atomic_add_fetch(&ga, 3, __ATOMIC_ACQ_REL) == 18 && ga == 18) ok += 8;\n"
        "  if (__atomic_fetch_sub(&ga, 2, __ATOMIC_ACQ_REL) == 18 && ga == 16) ok += 16;\n"
        "  if (__atomic_sub_fetch(&ga, 1, __ATOMIC_ACQ_REL) == 15 && ga == 15) ok += 32;\n"
        "  if (__atomic_exchange_n(&ga, 7, __ATOMIC_SEQ_CST) == 15 && ga == 7) ok += 64;\n"
        "  long exp = 7;\n"
        "  if (__atomic_compare_exchange_n(&ga, &exp, 9, 0,\n"
        "                                  __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST) == 1 &&\n"
        "      ga == 9) ok += 128;\n"
        "  long exp2 = 100;\n"
        "  if (__atomic_compare_exchange_n(&ga, &exp2, 11, 0,\n"
        "                                  __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST) == 0 &&\n"
        "      exp2 == 9 && ga == 9) ok += 256;\n"
        "  __atomic_store_n(&gi, 0xF0, __ATOMIC_RELAXED);\n"
        "  if (__atomic_fetch_or(&gi, 0x0F, __ATOMIC_SEQ_CST) == 0xF0 && gi == 0xFF) ok += 512;\n"
        "  if (__atomic_fetch_and(&gi, 0x3C, __ATOMIC_SEQ_CST) == 0xFF && gi == 0x3C) ok += 1024;\n"
        "  if (__atomic_fetch_xor(&gi, 0xFF, __ATOMIC_SEQ_CST) == 0x3C && gi == 0xC3) ok += 2048;\n"
        "  if (__sync_bool_compare_and_swap(&gi, 0xC3, 0x55) == 1 && gi == 0x55) ok += 4096;\n"
        "  if (__sync_val_compare_and_swap(&gi, 0x55, 0x77) == 0x55 && gi == 0x77) ok += 8192;\n"
        "  __atomic_store_n(&gc, 250, __ATOMIC_RELAXED);\n"
        "  if (__atomic_fetch_add(&gc, 10, __ATOMIC_SEQ_CST) == 250 && gc == 4) ok += 16384;\n"
        "  __atomic_store_n(&gs, 0x1234, __ATOMIC_RELAXED);\n"
        "  if (__atomic_exchange_n(&gs, 0xABCD, __ATOMIC_SEQ_CST) == 0x1234 &&\n"
        "      gs == 0xABCD) ok += 32768;\n"
        "  __atomic_thread_fence(__ATOMIC_SEQ_CST);\n"
        "  __barrier();\n"
        "  return ok;\n"
        "}\n";
    long r = -1;
    TEST_CHECK_EQ_U(ctx, compile_and_call(src, "main", 0, 0, &r), 0);
    TEST_CHECK_EQ_U(ctx, r, 65535);

    const char *mmio_src =
        "int main(void) {\n"
        "  long v = 0;\n"
        "  __builtin_mmio_write64(&v, 0x1122334455667788L);\n"
        "  if (__builtin_mmio_read64(&v) != 0x1122334455667788L) return 0;\n"
        "  unsigned int w = 0;\n"
        "  __builtin_mmio_write32(&w, 0xDEADBEEFu);\n"
        "  if (__builtin_mmio_read32(&w) != 0xDEADBEEFu) return 0;\n"
        "  unsigned short h = 0;\n"
        "  __builtin_mmio_write16(&h, 0xBEEF);\n"
        "  if (__builtin_mmio_read16(&h) != 0xBEEF) return 0;\n"
        "  unsigned char b = 0;\n"
        "  __builtin_mmio_write8(&b, 0xA5);\n"
        "  if (__builtin_mmio_read8(&b) != 0xA5) return 0;\n"
        "  return 1;\n"
        "}\n";
    r = -1;
    TEST_CHECK_EQ_U(ctx, compile_and_call(mmio_src, "main", 0, 0, &r), 0);
    TEST_CHECK_EQ_U(ctx, r, 1);
}

static void test_percore_gs_access(test_ctx_t *ctx)
{
    int off = mp_tls_alloc((int)sizeof(long));
    TEST_CHECK_MSG(ctx, off >= 0, "mp_tls_alloc failed");
    if (off < 0)
        return;
    TLS void *slot = mp_tls_get(off);
    TEST_CHECK_MSG(ctx, slot != NULL, "mp_tls_get returned NULL");
    if (slot == NULL)
        return;

    const char *src =
        "long gs_rw(__percore long *p, long v) {\n"
        "  long old = *p;\n"
        "  *p = v;\n"
        "  return old;\n"
        "}\n"
        "int main(void) { return 0; }\n";
    long old1 = -1, old2 = -1;
    TEST_CHECK_EQ_U(ctx, compile_and_call(src, "gs_rw",
                                          (long)(uintptr_t)slot, 0x1234L, &old1), 0);
    TEST_CHECK_EQ_U(ctx, compile_and_call(src, "gs_rw",
                                          (long)(uintptr_t)slot, 0x5678L, &old2), 0);
    TEST_CHECK_EQ_U(ctx, old2, 0x1234L);
    (void)old1;
}

static const char *kernel_include_cb(void *ctx, const char *name, int is_angle,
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
    return NULL;
}

static const char *selfhost_include_cb(void *ctx, const char *name, int is_angle,
                                       size_t *len)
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

static int map_user_region(cs_id tid, uint64_t addr, size_t len)
{
    const size_t chunk = 4UL * 1024 * 1024;
    size_t off = 0;
    while (off < len) {
        size_t n = len - off;
        if (n > chunk)
            n = chunk;
        cs_id shmid = 0;
        cs_error err = task_map(tid, NULL, (intptr_t)(addr + off), n,
                                task_map_none, task_map_perm_writeonly,
                                task_map_perm_writeonly, 0, &shmid);
        if (err != CS_OK)
            return -1;
        off += n;
    }
    return 0;
}

static int user_page_alias(cs_id tid, uint64_t addr, void **alias)
{
    intptr_t phys = 0;
    if (task_virttophys(tid, (intptr_t)(addr & ~(uint64_t)4095), &phys) != CS_OK)
        return -1;
    intptr_t kv = vmem_phystovirt(phys, KiB(4), vmem_flags_cachewriteback);
    if (kv == 0)
        return -1;
    *alias = (void *)(uintptr_t)kv;
    return 0;
}

static int copy_user_bytes(cs_id tid, uint64_t addr, uint8_t *dst, size_t len)
{
    size_t done = 0;
    while (done < len) {
        uint64_t va = addr + done;
        void *alias = NULL;
        if (user_page_alias(tid, va, &alias) != 0)
            return -1;
        size_t off = (size_t)(va & 4095);
        size_t n = KiB(4) - off;
        if (n > len - done)
            n = len - done;
        memcpy(dst + done, (uint8_t *)alias + off, n);
        done += n;
    }
    return 0;
}

static bool wait_user_magic(volatile unsigned long *alias,
                            unsigned long want, uint64_t timeout_ns)
{
    timer_timeout_t to;
    timer_timeout_start(&to, timeout_ns);
    while (*alias != want && !timer_timeout_expired(&to))
        task_yield();
    return *alias == want;
}

// Compile the real kernel/common C amalgamation on-device. This is the
// "TinyCC compiles the kernel" milestone: it exercises the OS headers, kernel
// C dialect, intrinsics, and large .bss placement without needing a toy shim.
static void test_kernel_compile(test_ctx_t *ctx)
{
    tinycc_result_t res;
    int rc = tinycc_compile_ex(tinycc_kernel_src, 0xFFFFFFFF80200000ULL,
                               kernel_include_cb, NULL, &res);
    TEST_CHECK_EQ_U(ctx, rc, 0);
    if (rc != 0) {
        DEBUG_PRINT("[TinyCC] kernel compile failed: ");
        DEBUG_PRINT(res.err);
        DEBUG_PRINT(" line=");
        { char lb[24]; DEBUG_PRINT(ltoa((long long)res.line, lb, 10)); }
        DEBUG_PRINT("\r\n");
        tinycc_result_free(&res);
        return;
    }
    TEST_CHECK(ctx, res.elf != NULL);
    TEST_CHECK(ctx, res.bss_len >= 128UL * 1024 * 1024);
    TEST_CHECK(ctx, res.elf_len < 4UL * 1024 * 1024);

    static const char *const syms[] = {
        "main", "elf_load", "ParseAndSaveBootInformation",
        "bootstrap_malloc", "memset", "itoa",
    };
    for (unsigned i = 0; i < sizeof(syms) / sizeof(syms[0]); i++) {
        uint64_t addr = 0, size = 0;
        int kind = 0;
        TEST_CHECK_EQ_U(ctx, tinycc_find_symbol(&res, syms[i], &addr, &size, &kind), 0);
        TEST_CHECK(ctx, kind == 1);
    }
    uint64_t addr = 0, size = 0;
    int kind = 0;
    TEST_CHECK_EQ_U(ctx, tinycc_find_symbol(&res, "bootstrap_alloc_area",
                                            &addr, &size, &kind), 0);
    TEST_CHECK_EQ_U(ctx, kind, 2);
    TEST_CHECK_EQ_U(ctx, size, 128UL * 1024 * 1024);
    TEST_CHECK(ctx, addr >= res.bss_addr &&
                    addr + size <= res.bss_addr + res.bss_len);

    tinycc_asm_result_t asmres;
    int arc = tinycc_assemble_boot(tinycc_boot_asm, tinycc_trampoline_asm, &asmres);
    TEST_CHECK_EQ_U(ctx, arc, 0);
    if (arc != 0) {
        DEBUG_PRINT("[TinyCC] boot asm failed: ");
        DEBUG_PRINT(asmres.err);
        DEBUG_PRINT(" line=");
        { char lb[24]; DEBUG_PRINT(ltoa((long long)asmres.err_line, lb, 10)); }
        DEBUG_PRINT("\r\n");
    }
    if (arc == 0) {
        TEST_CHECK_EQ_U(ctx, asmres.boot_len, 411);
        TEST_CHECK_EQ_U(ctx, asmres.tramp_len, 238);
        TEST_CHECK_EQ_U(ctx, asmres.entry, 0x10002eUL);
        TEST_CHECK_EQ_U(ctx, asmres.nrelocs, 3);
        uint8_t *image = NULL;
        size_t image_len = 0;
        tinycc_kernel_image_info_t info;
        TEST_CHECK_EQ_U(ctx, tinycc_kernel_image_build(
                                &res, &asmres, &image, &image_len, &info), 0);
        if (image != NULL) {
            uint64_t main_addr = 0;
            TEST_CHECK_EQ_U(ctx, tinycc_find_symbol(&res, "main", &main_addr, NULL, NULL), 0);
            TEST_CHECK_EQ_U(ctx, info.entry, asmres.entry);
            TEST_CHECK_EQ_U(ctx, info.main_addr, main_addr);
            TEST_CHECK_EQ_U(ctx, info.kernel_end_phys,
                            res.bss_addr + res.bss_len - 0xFFFFFFFF80000000ULL);
            TEST_CHECK(ctx, image_len > 0 && image_len < 1024UL * 1024);
            TEST_CHECK_EQ_U(ctx, image[0], 0x7f);
            TEST_CHECK_EQ_U(ctx, image[1], 'E');
            TEST_CHECK_EQ_U(ctx, image[2], 'L');
            TEST_CHECK_EQ_U(ctx, image[3], 'F');
            TEST_CHECK_EQ_U(ctx, (uint64_t)image[56] | ((uint64_t)image[57] << 8), 7);
            free(image);
        }
    }
    tinycc_asm_result_free(&asmres);
    tinycc_result_free(&res);
}

// Full two-stage on-device bootstrap: stage-1 (this module) compiles the
// embedded stage-2 compiler and runs it as a ring-3 user task; stage-2 compiles
// the embedded compiler core again into a stage-3 ELF; the test loads and runs
// stage-3, which compiles a probe program and reports success.
static void test_selfhost_bootstrap(test_ctx_t *ctx)
{
    tinycc_result_t stage2;
    int rc = tinycc_compile_ex(tinycc_selfhost_stage2_src, 0x400000ULL,
                               selfhost_include_cb, NULL, &stage2);
    TEST_CHECK_EQ_U(ctx, rc, 0);
    if (rc != 0) {
        DEBUG_PRINT("[TinyCC] stage1 compile failed: ");
        DEBUG_PRINT(stage2.err);
        DEBUG_PRINT("\r\n");
        tinycc_result_free(&stage2);
        return;
    }
    TEST_CHECK(ctx, stage2.elf != NULL);
    if (stage2.elf == NULL) {
        tinycc_result_free(&stage2);
        return;
    }

    cs_id tid2 = 0;
    cs_error err = task_create_kernel("tinycc_stage2", task_permissions_none, &tid2);
    TEST_CHECK_EQ_U(ctx, err, CS_OK);
    if (err != CS_OK) {
        tinycc_result_free(&stage2);
        return;
    }
    TEST_CHECK_EQ_U(ctx, map_user_region(tid2, TINYCC_SH_HEAP_BASE,
                                         TINYCC_SH_HEAP_SIZE), 0);
    TEST_CHECK_EQ_U(ctx, map_user_region(tid2, TINYCC_SH_RESULT_ADDR, KiB(4)), 0);
    TEST_CHECK_EQ_U(ctx, map_user_region(tid2, TINYCC_SH_ELF_ADDR,
                                         TINYCC_SH_MAX_ELF), 0);

    void *res_alias = NULL;
    TEST_CHECK_EQ_U(ctx, user_page_alias(tid2, TINYCC_SH_RESULT_ADDR, &res_alias), 0);
    if (res_alias != NULL)
        memset(res_alias, 0, sizeof(tinycc_selfhost_result_t));

    void (*entry2)(void *) = NULL;
    TEST_CHECK_EQ_U(ctx, user_elf_load(tid2, stage2.elf, stage2.elf_len, &entry2), 0);
    TEST_CHECK_EQ_U(ctx, task_start_kernel(tid2, (void *)entry2, NULL), CS_OK);

    volatile unsigned long *magic2 = (volatile unsigned long *)res_alias;
    bool stage2_done = res_alias != NULL &&
        wait_user_magic(magic2, TINYCC_SH_MAGIC_STAGE2, SEC(30));
    TEST_CHECK(ctx, stage2_done);
    if (!stage2_done) {
        task_end_kernel(tid2);
        tinycc_result_free(&stage2);
        return;
    }
    tinycc_selfhost_result_t r2;
    memcpy(&r2, res_alias, sizeof(r2));
    TEST_CHECK_EQ_U(ctx, r2.rc, 0);
    TEST_CHECK(ctx, r2.elf_len > 0 && r2.elf_len <= TINYCC_SH_MAX_ELF);
    TEST_CHECK(ctx, r2.main_addr >= 0x400000UL &&
                    r2.main_addr < 0x400000UL + r2.text_len);
    TEST_CHECK(ctx, r2.heap_peak > 0);
    if (r2.rc != 0) {
        DEBUG_PRINT("[TinyCC] stage2 compile failed: ");
        DEBUG_PRINT(r2.err);
        DEBUG_PRINT(" line=");
        { char lb[24]; DEBUG_PRINT(ltoa((long long)r2.err_line, lb, 10)); }
        DEBUG_PRINT("\r\n");
    }
    if (r2.rc != 0 || r2.elf_len == 0 || r2.elf_len > TINYCC_SH_MAX_ELF) {
        task_end_kernel(tid2);
        tinycc_result_free(&stage2);
        return;
    }

    uint8_t *stage3_elf = (uint8_t *)malloc((size_t)r2.elf_len);
    TEST_CHECK(ctx, stage3_elf != NULL);
    if (stage3_elf == NULL) {
        task_end_kernel(tid2);
        tinycc_result_free(&stage2);
        return;
    }
    TEST_CHECK_EQ_U(ctx, copy_user_bytes(tid2, TINYCC_SH_ELF_ADDR, stage3_elf,
                                         (size_t)r2.elf_len), 0);
    task_end_kernel(tid2);
    tinycc_result_free(&stage2);

    cs_id tid3 = 0;
    err = task_create_kernel("tinycc_stage3", task_permissions_none, &tid3);
    TEST_CHECK_EQ_U(ctx, err, CS_OK);
    if (err == CS_OK) {
        TEST_CHECK_EQ_U(ctx, map_user_region(tid3, TINYCC_SH_HEAP_BASE,
                                             TINYCC_SH_HEAP_SIZE), 0);
        TEST_CHECK_EQ_U(ctx, map_user_region(tid3, TINYCC_SH_RESULT_ADDR, KiB(4)), 0);
        void *probe_alias = NULL;
        TEST_CHECK_EQ_U(ctx, user_page_alias(tid3, TINYCC_SH_RESULT_ADDR, &probe_alias), 0);
        if (probe_alias != NULL)
            memset(probe_alias, 0, sizeof(tinycc_selfhost_result_t));

        void (*entry3)(void *) = NULL;
        TEST_CHECK_EQ_U(ctx, user_elf_load(tid3, stage3_elf, (size_t)r2.elf_len, &entry3), 0);
        TEST_CHECK_EQ_U(ctx, task_start_kernel(tid3, (void *)entry3, NULL), CS_OK);

        volatile unsigned long *magic3 = (volatile unsigned long *)probe_alias;
        bool stage3_done = probe_alias != NULL &&
            wait_user_magic(magic3, TINYCC_SH_MAGIC_PROBE, SEC(10));
        TEST_CHECK(ctx, stage3_done);
        if (stage3_done) {
            tinycc_selfhost_result_t r3;
            memcpy(&r3, probe_alias, sizeof(r3));
            TEST_CHECK_EQ_U(ctx, r3.rc, 0);
            TEST_CHECK_EQ_U(ctx, r3.entry, 1); // probe ELF magic validated
            TEST_CHECK_EQ_U(ctx, r3.attr_ok, 1); // stage-3 retains attributes
            TEST_CHECK(ctx, r3.elf_len > 0);
            TEST_CHECK(ctx, r3.text_len > 0);
            TEST_CHECK(ctx, r3.main_addr >= 0x400000UL &&
                            r3.main_addr < 0x400000UL + r3.text_len);
            if (r3.rc == 0 && r3.entry == 1)
                DEBUG_PRINT("TINYCC-SELFHOST-OK\r\n");
        }
        task_end_kernel(tid3);
    }
    free(stage3_elf);
}

static void test_char_escapes(test_ctx_t *ctx)
{
    const char *src =
        "int main() {\n"
        "  int a = '\\f'; int b = '\\v'; int c = '\\a'; int d = '\\b';\n"
        "  int e = '\\?'; int f = '\\101'; int g = '\\x42';\n"
        "  return a + b + c + d + e + f + g;\n"
        "}\n";
    // 12 + 11 + 7 + 8 + 63 + 65 + 66 = 232
    long r = -1;
    TEST_CHECK_EQ_U(ctx, compile_and_call(src, "main", 0, 0, &r), 0);
    TEST_CHECK_EQ_U(ctx, r, 232);
}

static void test_error_reporting(test_ctx_t *ctx)
{
    tinycc_result_t res;
    TEST_CHECK(ctx, tinycc_compile("int main() { return missing; }", &res) != 0);
    TEST_CHECK(ctx, res.err[0] != 0);
    tinycc_result_free(&res);

    TEST_CHECK(ctx, tinycc_compile("int main( {", &res) != 0);
    TEST_CHECK(ctx, res.err[0] != 0);
    tinycc_result_free(&res);
}

void tinycc_register_tests(void)
{
    static const struct { const char *name; test_fn_t fn; test_run_t run; } tests[] = {
        {"add_main", test_add_main, TEST_RUN_INLINE},
        {"recursion_loop_globals", test_recursion_loop_globals, TEST_RUN_INLINE},
        {"arrays_pointers_strings", test_arrays_pointers_strings, TEST_RUN_INLINE},
        {"control_flow_ops", test_control_flow_ops, TEST_RUN_INLINE},
        {"increment_char_cast", test_increment_char_cast, TEST_RUN_INLINE},
        {"elf_loader_accepts_image", test_elf_loader_accepts_image, TEST_RUN_INLINE},
        {"structs_typedefs_enums_switch", test_structs_typedefs_enums_switch, TEST_RUN_INLINE},
        {"function_pointers", test_function_pointers, TEST_RUN_INLINE},
        {"initializer_lists", test_initializer_lists, TEST_RUN_INLINE},
        {"preprocessor", test_preprocessor, TEST_RUN_INLINE},
        {"static_locals", test_static_locals, TEST_RUN_INLINE},
        {"goto_labels", test_goto_labels, TEST_RUN_INLINE},
        {"includes", test_includes, TEST_RUN_INLINE},
        {"unsigned_semantics", test_unsigned_semantics, TEST_RUN_INLINE},
        {"short_types", test_short_types, TEST_RUN_INLINE},
        {"many_args", test_many_args, TEST_RUN_INLINE},
        {"prototypes_string_concat", test_prototypes_and_string_concat, TEST_RUN_INLINE},
        {"bitfields", test_bitfields, TEST_RUN_INLINE},
        {"designated_initializers", test_designated_initializers, TEST_RUN_INLINE},
        {"qualifiers_attributes", test_qualifiers_attributes, TEST_RUN_INLINE},
        {"forward_structs", test_forward_structs, TEST_RUN_INLINE},
        {"unions", test_unions, TEST_RUN_INLINE},
        {"bool_type", test_bool_type, TEST_RUN_INLINE},
        {"packed_structs", test_packed_structs, TEST_RUN_INLINE},
        {"flexible_array_member", test_flexible_array_member, TEST_RUN_INLINE},
        {"generic_selection", test_generic_selection, TEST_RUN_INLINE},
        {"language_edge_cases", test_language_edge_cases, TEST_RUN_INLINE},
        {"user_task_executes_compiled_elf", test_user_task_executes_compiled_elf, TEST_RUN_TASK},
        {"char_escapes", test_char_escapes, TEST_RUN_INLINE},
        {"naked_and_cap_dialect", test_naked_and_cap_dialect, TEST_RUN_INLINE},
        {"atomics_and_mmio", test_atomics_and_mmio, TEST_RUN_INLINE},
        {"percore_gs_access", test_percore_gs_access, TEST_RUN_INLINE},
        {"kernel_compile", test_kernel_compile, TEST_RUN_TASK},
        {"selfhost_bootstrap", test_selfhost_bootstrap, TEST_RUN_TASK},
        {"error_reporting", test_error_reporting, TEST_RUN_INLINE},
    };
    for (unsigned i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
        test_def_t d;
        memset(&d, 0, sizeof(d));
        d.suite = "TinyCC";
        d.name = tests[i].name;
        d.fn = tests[i].fn;
        d.run = tests[i].run;
        d.flags = TEST_FLAG_NONE;
        test_register(&d);
    }
}

int module_init(void)
{
    tinycc_register_tests();
    return 0;
}
