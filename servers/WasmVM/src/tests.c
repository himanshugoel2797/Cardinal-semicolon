// Copyright (c) 2026 Himanshu Goel
// MIT License
//
// In-OS tests for WasmVM using a wasm32 fixture compiled by host Clang from
// testdata/prog.c and embedded at build time.

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <types.h>

#include "wasmvm.h"
#include "wasm_test_prog.h"
#include "wasm_test_prog_o0.h"
#include "wasm_test_service.h"
#include "SysTest/test.h"

static int call1(wasm_module_t *m, const char *name, uint64_t a0, uint64_t *out)
{
    uint64_t args[2] = {a0, 0};
    return wasm_call(m, name, args, 1, out);
}

static void test_wasm_load_and_calls(test_ctx_t *ctx)
{
    wasm_module_t *m = NULL;
    int rc = wasm_load(wasm_test_prog, wasm_test_prog_len, &m);
    TEST_CHECK_EQ_U(ctx, rc, 0);
    if (rc != 0)
        return;

    uint64_t r = 0;
    uint64_t a2[2] = {40, 2};
    TEST_CHECK_EQ_U(ctx, wasm_call(m, "add", a2, 2, &r), 0);
    TEST_CHECK_EQ_U(ctx, r, 42);

    TEST_CHECK_EQ_U(ctx, call1(m, "fib", 10, &r), 0);
    TEST_CHECK_EQ_U(ctx, r, 55);

    TEST_CHECK_EQ_U(ctx, call1(m, "sum", 10, &r), 0);
    TEST_CHECK_EQ_U(ctx, r, 55);

    TEST_CHECK_EQ_U(ctx, wasm_call(m, "strings", NULL, 0, &r), 0);
    TEST_CHECK_EQ_U(ctx, r, 844);

    TEST_CHECK_EQ_U(ctx, call1(m, "ops", (uint64_t)(uint32_t)(int32_t)-3, &r), 0);
    TEST_CHECK_EQ_U(ctx, r, 112);

    uint64_t zero[2] = {0, 0};
    TEST_CHECK_EQ_U(ctx, wasm_call(m, "main", zero, 2, &r), 0);
    TEST_CHECK_EQ_U(ctx, r, 117);


    // Function pointer dispatch and switch both work in the optimized fixture.
    uint64_t ind0[2] = {0, 41};
    uint64_t ind1[2] = {1, 21};
    TEST_CHECK_EQ_U(ctx, wasm_call(m, "indirect", ind0, 2, &r), 0);
    TEST_CHECK_EQ_U(ctx, r, 42);
    TEST_CHECK_EQ_U(ctx, wasm_call(m, "indirect", ind1, 2, &r), 0);
    TEST_CHECK_EQ_U(ctx, r, 42);
    TEST_CHECK_EQ_U(ctx, call1(m, "sw", 2, &r), 0);
    TEST_CHECK_EQ_U(ctx, r, 30);
    TEST_CHECK_EQ_U(ctx, call1(m, "sw", 9, &r), 0);
    TEST_CHECK_EQ_U(ctx, r, 50);

    // Missing export / wrong arg count are clean errors, not crashes.
    TEST_CHECK(ctx, wasm_call(m, "no_such_export", NULL, 0, &r) != 0);
    TEST_CHECK(ctx, call1(m, "add", 1, &r) != 0);

    wasm_free(m);
}

static void test_wasm_memory(test_ctx_t *ctx)
{
    wasm_module_t *m = NULL;
    TEST_CHECK_EQ_U(ctx, wasm_load(wasm_test_prog, wasm_test_prog_len, &m), 0);
    if (m == NULL)
        return;
    uint8_t *mem = NULL;
    size_t len = 0;
    TEST_CHECK_EQ_U(ctx, wasm_memory(m, &mem, &len), 0);
    TEST_CHECK(ctx, mem != NULL);
    TEST_CHECK_EQ_U(ctx, len, 2 * 65536);
    // The fixture's data segment contains the string "cardinal\0" at 1024.
    TEST_CHECK_EQ_U(ctx, memcmp(mem + 1024, "cardinal", 8), 0);
    uint64_t r = 0;
    TEST_CHECK_EQ_U(ctx, wasm_call(m, "mem_size", NULL, 0, &r), 0);
    TEST_CHECK_EQ_U(ctx, r, 2);
    uint64_t one = 1;
    TEST_CHECK_EQ_U(ctx, wasm_call(m, "mem_grow", &one, 1, &r), 0);
    TEST_CHECK_EQ_U(ctx, r, 2);
    TEST_CHECK_EQ_U(ctx, wasm_call(m, "mem_size", NULL, 0, &r), 0);
    TEST_CHECK_EQ_U(ctx, r, 3);
    TEST_CHECK_EQ_U(ctx, wasm_memory(m, &mem, &len), 0);
    TEST_CHECK_EQ_U(ctx, len, 3 * 65536);
    wasm_free(m);
}

static void test_wasm_rejects_bad_input(test_ctx_t *ctx)
{
    wasm_module_t *m = NULL;
    static const uint8_t bad_magic[8] = {0, 'x', 's', 'm', 1, 0, 0, 0};
    TEST_CHECK(ctx, wasm_load(bad_magic, sizeof(bad_magic), &m) != 0);
    TEST_CHECK(ctx, m == NULL);
    TEST_CHECK(ctx, wasm_load(NULL, 0, &m) != 0);
    static const uint8_t truncated[12] = {0, 'a', 's', 'm', 1, 0, 0, 0, 1, 20, 0, 0};
    TEST_CHECK(ctx, wasm_load(truncated, sizeof(truncated), &m) != 0);
}

static void test_wasm_o0_br_table(test_ctx_t *ctx)
{
    wasm_module_t *m = NULL;
    int rc = wasm_load(wasm_test_prog_o0, wasm_test_prog_o0_len, &m);
    TEST_CHECK_EQ_U(ctx, rc, 0);
    if (rc != 0)
        return;
    uint64_t r = 0;
    uint64_t zero[2] = {0, 0};
    TEST_CHECK_EQ_U(ctx, wasm_call(m, "main", zero, 2, &r), 0);
    TEST_CHECK_EQ_U(ctx, r, 117);
    TEST_CHECK_EQ_U(ctx, call1(m, "sw", 2, &r), 0);
    TEST_CHECK_EQ_U(ctx, r, 30);
    TEST_CHECK_EQ_U(ctx, call1(m, "sw", 9, &r), 0);
    TEST_CHECK_EQ_U(ctx, r, 50);
    uint64_t ind[2] = {0, 41};
    TEST_CHECK_EQ_U(ctx, wasm_call(m, "indirect", ind, 2, &r), 0);
    TEST_CHECK_EQ_U(ctx, r, 42);
    wasm_free(m);
}

typedef struct {
    int log_value;
    int ipc_endpoint;
    int ipc_op;
    int ipc_arg;
} service_host_state_t;

static int host_log(void *ctx, const uint64_t *args, uint32_t nargs,
                    uint64_t *results)
{
    (void)results;
    if (nargs != 1)
        return -1;
    ((service_host_state_t *)ctx)->log_value = (int)(uint32_t)args[0];
    return 0;
}

static int host_ipc_call(void *ctx, const uint64_t *args, uint32_t nargs,
                         uint64_t *results)
{
    if (nargs != 3)
        return -1;
    service_host_state_t *st = (service_host_state_t *)ctx;
    st->ipc_endpoint = (int)(uint32_t)args[0];
    st->ipc_op = (int)(uint32_t)args[1];
    st->ipc_arg = (int)(uint32_t)args[2];
    results[0] = (uint32_t)(st->ipc_endpoint * 100 + st->ipc_op * 10 + st->ipc_arg);
    return 0;
}

static void test_wasm_host_imports(test_ctx_t *ctx)
{
    service_host_state_t st;
    memset(&st, 0, sizeof(st));
    wasm_host_import_t imports[2] = {
        {"cardinal", "log", host_log, &st},
        {"cardinal", "ipc_call", host_ipc_call, &st},
    };
    wasm_module_t *m = NULL;
    TEST_CHECK_EQ_U(ctx, wasm_load_ex(wasm_test_service, wasm_test_service_len,
                                      imports, 2, &m), 0);
    if (m != NULL) {
        uint64_t arg = 5;
        uint64_t r = 0;
        TEST_CHECK_EQ_U(ctx, wasm_call(m, "service_main", &arg, 1, &r), 0);
        TEST_CHECK_EQ_U(ctx, r, 130);
        TEST_CHECK_EQ_U(ctx, st.log_value, 15);
        TEST_CHECK_EQ_U(ctx, st.ipc_endpoint, 1);
        TEST_CHECK_EQ_U(ctx, st.ipc_op, 2);
        TEST_CHECK_EQ_U(ctx, st.ipc_arg, 10);
        wasm_free(m);
    }

    m = NULL;
    TEST_CHECK(ctx, wasm_load(wasm_test_service, wasm_test_service_len, &m) != 0);
    TEST_CHECK(ctx, m == NULL);
    wasm_host_import_t partial[1] = {{"cardinal", "log", host_log, &st}};
    TEST_CHECK(ctx, wasm_load_ex(wasm_test_service, wasm_test_service_len,
                                 partial, 1, &m) != 0);
    TEST_CHECK(ctx, m == NULL);
}

void wasmvm_register_tests(void)
{
    static const struct { const char *name; test_fn_t fn; } tests[] = {
        {"load_and_calls", test_wasm_load_and_calls},
        {"memory_and_data", test_wasm_memory},
        {"rejects_bad_input", test_wasm_rejects_bad_input},
        {"o0_br_table", test_wasm_o0_br_table},
        {"host_imports", test_wasm_host_imports},
    };
    for (unsigned i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
        test_def_t d;
        memset(&d, 0, sizeof(d));
        d.suite = "WasmVM";
        d.name = tests[i].name;
        d.fn = tests[i].fn;
        d.run = TEST_RUN_INLINE;
        d.flags = TEST_FLAG_NONE;
        test_register(&d);
    }
}

int module_init(void)
{
    wasmvm_register_tests();
    return 0;
}
