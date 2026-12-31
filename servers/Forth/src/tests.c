// Copyright (c) 2026 Himanshu Goel
// MIT License
//
// In-OS tests for the Forth runtime.

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <types.h>

#include "forth.h"
#include "SysTest/test.h"

static bool run_src(test_ctx_t *ctx, const char *src, const char *expect_out)
{
    forth_t *f = forth_create();
    TEST_CHECK(ctx, f != NULL);
    if (f == NULL)
        return false;
    int rc = forth_eval(f, src);
    int len = 0;
    const char *out = forth_output(f, &len);
    bool ok = (rc == 0);
    if (!ok) {
        DEBUG_PRINT("[Forth] eval failed: ");
        DEBUG_PRINT(forth_error(f));
        DEBUG_PRINT("\r\n");
    }
    if (expect_out != NULL) {
        size_t elen = strlen(expect_out);
        if ((size_t)len != elen || memcmp(out, expect_out, elen) != 0) {
            DEBUG_PRINT("[Forth] output mismatch: got '");
            DEBUG_PRINT(out);
            DEBUG_PRINT("'\r\n");
            ok = false;
        }
    }
    TEST_CHECK(ctx, ok);
    forth_destroy(f);
    return ok;
}

static void test_forth_arithmetic(test_ctx_t *ctx)
{
    run_src(ctx, "2 3 + 4 * .", "20 ");
    run_src(ctx, "10 3 / . 10 3 mod .", "3 1 ");
    run_src(ctx, "0x10 2 lshift . 0xff 3 and .", "64 3 ");
    run_src(ctx, "5 >r r@ r> + .", "10 ");
    run_src(ctx, "1 2 2dup + . . .", "3 2 1 ");
    run_src(ctx, "5 1 2 2drop .", "5 ");
    run_src(ctx, "1 2 3 4 2swap . . . .", "2 1 4 3 ");
    run_src(ctx, "10 20 30 2 pick .", "10 ");
}

static void test_forth_definitions(test_ctx_t *ctx)
{
    run_src(ctx, ": square dup * ; 7 square .", "49 ");
    run_src(ctx, ": fact dup 1 <= if drop 1 else dup 1- fact * then ; 6 fact .", "720 ");
}

static void test_forth_control_flow(test_ctx_t *ctx)
{
    run_src(ctx, ": count5 0 begin 1 + dup 5 >= until . ; count5", "5 ");
    run_src(ctx, ": count5b 0 begin dup 5 < while 1 + repeat . ; count5b", "5 ");
    run_src(ctx, ": pair 0 0 begin 1 + swap 2 + swap dup 3 >= until . . ; pair", "3 6 ");
}

static void test_forth_memory_and_output(test_ctx_t *ctx)
{
    run_src(ctx, "variable x 42 x ! x @ .", "42 ");
    run_src(ctx, "10 constant ten ten ten + .", "20 ");
    run_src(ctx, "65 emit 66 emit cr", "AB\n");
    run_src(ctx, "3 4 5 .s", "<3> 3 4 5 ");
    run_src(ctx, "create x 42 , x @ .", "42 ");
    run_src(ctx, "words", NULL);
    run_src(ctx, ": hi .\" hello\" ; hi", "hello");
    run_src(ctx, ".\" direct\"", "direct");
}

static void test_forth_errors(test_ctx_t *ctx)
{
    forth_t *f = forth_create();
    TEST_CHECK(ctx, f != NULL);
    if (f == NULL)
        return;
    TEST_CHECK(ctx, forth_eval(f, "1 0 /") != 0);
    TEST_CHECK(ctx, forth_error(f)[0] != 0);
    TEST_CHECK(ctx, forth_eval(f, "no_such_word") != 0);
    TEST_CHECK(ctx, forth_eval(f, ": broken if ;") != 0);
    TEST_CHECK(ctx, forth_eval(f, "1 2 +") == 0);
    TEST_CHECK_EQ_U(ctx, forth_depth(f), 1);
    TEST_CHECK_EQ_U(ctx, (uint64_t)forth_pop(f), 3);
    forth_destroy(f);
}

void forth_register_tests(void)
{
    static const struct { const char *name; test_fn_t fn; } tests[] = {
        {"arithmetic", test_forth_arithmetic},
        {"definitions", test_forth_definitions},
        {"control_flow", test_forth_control_flow},
        {"memory_and_output", test_forth_memory_and_output},
        {"errors", test_forth_errors},
    };
    for (unsigned i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
        test_def_t d;
        memset(&d, 0, sizeof(d));
        d.suite = "Forth";
        d.name = tests[i].name;
        d.fn = tests[i].fn;
        d.run = TEST_RUN_INLINE;
        d.flags = TEST_FLAG_NONE;
        test_register(&d);
    }
}

