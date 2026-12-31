// Copyright (c) 2026 Himanshu Goel
// MIT License
//
// Host-side tests for the Forth runtime (same cases as the in-OS suite).

#include <stdint.h>
#include <stddef.h>
#include <string.h>

#include "test_framework.h"
#include "forth.h"

static void run(const char *src, const char *expect)
{
    forth_t *f = forth_create();
    CHECK(f != NULL);
    if (f == NULL) return;
    int rc = forth_eval(f, src);
    int len = 0;
    const char *out = forth_output(f, &len);
    CHECK_EQ_U(rc, 0);
    if (expect != NULL) {
        CHECK_EQ_U((size_t)len, strlen(expect));
        CHECK(len == (int)strlen(expect) && memcmp(out, expect, (size_t)len) == 0);
    }
    forth_destroy(f);
}

void test_forth(void)
{
    run("2 3 + 4 * .", "20 ");
    run(": square dup * ; 7 square .", "49 ");
    run(": fact dup 1 <= if drop 1 else dup 1- fact * then ; 6 fact .", "720 ");
    run(": count5 0 begin 1 + dup 5 >= until . ; count5", "5 ");
    run(": count5b 0 begin dup 5 < while 1 + repeat . ; count5b", "5 ");
    run("variable x 42 x ! x @ .", "42 ");
    run("create x 42 , x @ .", "42 ");
    run("65 emit 66 emit cr", "AB\n");
    run(": hi .\" hello\" ; hi", "hello");
    run("words", NULL);

    forth_t *f = forth_create();
    CHECK(f != NULL);
    if (f != NULL) {
        CHECK(forth_eval(f, "1 0 /") != 0);
        CHECK(forth_error(f)[0] != 0);
        CHECK(forth_eval(f, "no_such_word") != 0);
        CHECK(forth_eval(f, ": broken if ;") != 0);
        CHECK_EQ_U(forth_eval(f, "1 2 +"), 0);
        CHECK_EQ_U(forth_depth(f), 1);
        CHECK_EQ_U((uint64_t)forth_pop(f), 3);
        forth_destroy(f);
    }
}
