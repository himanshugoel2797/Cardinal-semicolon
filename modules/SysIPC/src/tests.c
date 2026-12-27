// Copyright (c) 2026 Himanshu Goel
//
// This software is released under the MIT License.
// https://opensource.org/licenses/MIT
//
// SysTest suite for SysIPC. All tests run inline in the runner thread and use
// unique endpoint names; every endpoint and capability created is released
// before the test returns so reruns within one boot do not collide.

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>

#include "ipc.h"
#include "ipc_test_iface.h"
#include "SysTest/test.h"

static cs_error echo_handler(void *ctx, const void *req, uint32_t req_len, void *rep, uint32_t rep_len)
{
    (void)ctx;
    if (req_len != sizeof(uint64_t) || rep_len != sizeof(uint64_t))
        return CS_INVALIDARG;
    uint64_t v = 0;
    memcpy(&v, req, sizeof(v));
    memcpy(rep, &v, sizeof(v));
    return CS_OK;
}

typedef struct {
    uint64_t a;
    uint64_t b;
} add_req_t;

static cs_error add_handler(void *ctx, const void *req, uint32_t req_len, void *rep, uint32_t rep_len)
{
    (void)ctx;
    if (req_len != sizeof(add_req_t) || rep_len != sizeof(uint64_t))
        return CS_INVALIDARG;
    add_req_t in;
    memcpy(&in, req, sizeof(in));
    uint64_t out = in.a + in.b;
    memcpy(rep, &out, sizeof(out));
    return CS_OK;
}

static cs_error ping_handler(void *ctx, const void *req, uint32_t req_len, void *rep, uint32_t rep_len)
{
    (void)req;
    (void)rep;
    if (req_len != 0 || rep_len != 0)
        return CS_INVALIDARG;
    if (ctx != NULL)
        (*(int *)ctx)++;
    return CS_OK;
}

static const ipc_dispatch_entry_t test_dispatch[] = {
    { .op = 1, .req_size = sizeof(uint64_t), .rep_size = sizeof(uint64_t), .handler = echo_handler },
    { .op = 2, .req_size = sizeof(add_req_t), .rep_size = sizeof(uint64_t), .handler = add_handler },
    { .op = 3, .req_size = 0, .rep_size = 0, .handler = ping_handler },
};

static void test_roundtrip(test_ctx_t *ctx)
{
    ipc_cap_t owner = IPC_CAP_INVALID;
    ipc_cap_t client = IPC_CAP_INVALID;
    int ping_count = 0;

    cs_error err = ipc_endpoint_create("ipc_test_roundtrip", test_dispatch,
                                       (uint32_t)(sizeof(test_dispatch) / sizeof(test_dispatch[0])),
                                       &ping_count, &owner);
    TEST_CHECK_EQ_U(ctx, err, CS_OK);
    if (err != CS_OK)
        return;
    TEST_CHECK_NE_U(ctx, owner, IPC_CAP_INVALID);

    err = ipc_endpoint_lookup("ipc_test_roundtrip", &client);
    TEST_CHECK_EQ_U(ctx, err, CS_OK);
    if (err != CS_OK) {
        ipc_cap_release(owner);
        return;
    }
    TEST_CHECK_NE_U(ctx, client, IPC_CAP_INVALID);

    uint64_t v = 0x1122334455667788ull;
    uint64_t out = 0;
    err = ipc_call(client, 1, &v, sizeof(v), &out, sizeof(out));
    TEST_CHECK_EQ_U(ctx, err, CS_OK);
    TEST_CHECK_EQ_U(ctx, out, v);

    add_req_t ar = { .a = 10, .b = 32 };
    out = 0;
    err = ipc_call(owner, 2, &ar, sizeof(ar), &out, sizeof(out));
    TEST_CHECK_EQ_U(ctx, err, CS_OK);
    TEST_CHECK_EQ_U(ctx, out, 42);

    // Zero-length request/response may pass NULL pointers.
    err = ipc_call(owner, 3, NULL, 0, NULL, 0);
    TEST_CHECK_EQ_U(ctx, err, CS_OK);
    TEST_CHECK_EQ_U(ctx, ping_count, 1);

    // Releasing a client cap invalidates just that handle.
    TEST_CHECK_EQ_U(ctx, ipc_cap_release(client), CS_OK);
    TEST_CHECK_EQ_U(ctx, ipc_cap_release(client), CS_DNE);
    TEST_CHECK_EQ_U(ctx, ipc_call(client, 1, &v, sizeof(v), &out, sizeof(out)), CS_DNE);

    // Releasing the owner cap destroys the endpoint.
    TEST_CHECK_EQ_U(ctx, ipc_cap_release(owner), CS_OK);
    TEST_CHECK_EQ_U(ctx, ipc_call(owner, 1, &v, sizeof(v), &out, sizeof(out)), CS_DNE);
    ipc_cap_t stale = IPC_CAP_INVALID;
    TEST_CHECK_EQ_U(ctx, ipc_endpoint_lookup("ipc_test_roundtrip", &stale), CS_DNE);
}

static void test_rejections(test_ctx_t *ctx)
{
    ipc_cap_t owner = IPC_CAP_INVALID;
    int ping_count = 0;

    cs_error err = ipc_endpoint_create("ipc_test_reject", test_dispatch,
                                       (uint32_t)(sizeof(test_dispatch) / sizeof(test_dispatch[0])),
                                       &ping_count, &owner);
    TEST_CHECK_EQ_U(ctx, err, CS_OK);
    if (err != CS_OK)
        return;

    uint64_t v = 7;
    uint64_t out = 0;

    // Bad opcode.
    TEST_CHECK_EQ_U(ctx, ipc_call(owner, 99, &v, sizeof(v), &out, sizeof(out)), CS_DNE);

    // Wrong request/response sizes.
    TEST_CHECK_EQ_U(ctx, ipc_call(owner, 1, &v, sizeof(uint32_t), &out, sizeof(out)), CS_INVALIDARG);
    TEST_CHECK_EQ_U(ctx, ipc_call(owner, 1, &v, sizeof(v), &out, sizeof(uint32_t)), CS_INVALIDARG);

    // NULL pointers only rejected when the corresponding size is nonzero.
    TEST_CHECK_EQ_U(ctx, ipc_call(owner, 1, NULL, sizeof(v), &out, sizeof(out)), CS_INVALIDARG);
    TEST_CHECK_EQ_U(ctx, ipc_call(owner, 1, &v, sizeof(v), NULL, sizeof(out)), CS_INVALIDARG);
    TEST_CHECK_EQ_U(ctx, ipc_call(owner, 3, NULL, 0, NULL, 0), CS_OK);

    // Invalid capability handles.
    TEST_CHECK_EQ_U(ctx, ipc_call(IPC_CAP_INVALID, 1, &v, sizeof(v), &out, sizeof(out)), CS_DNE);
    TEST_CHECK_EQ_U(ctx, ipc_cap_release(IPC_CAP_INVALID), CS_DNE);

    // Released/stale capability.
    ipc_cap_t client = IPC_CAP_INVALID;
    TEST_CHECK_EQ_U(ctx, ipc_endpoint_lookup("ipc_test_reject", &client), CS_OK);
    TEST_CHECK_EQ_U(ctx, ipc_cap_release(client), CS_OK);
    TEST_CHECK_EQ_U(ctx, ipc_call(client, 1, &v, sizeof(v), &out, sizeof(out)), CS_DNE);
    TEST_CHECK_EQ_U(ctx, ipc_cap_release(client), CS_DNE);

    // Unknown endpoint lookup.
    ipc_cap_t unknown = IPC_CAP_INVALID;
    TEST_CHECK_EQ_U(ctx, ipc_endpoint_lookup("ipc_test_does_not_exist", &unknown), CS_DNE);

    // Duplicate endpoint name.
    ipc_cap_t dup_name = IPC_CAP_INVALID;
    TEST_CHECK_EQ_U(ctx, ipc_endpoint_create("ipc_test_reject", test_dispatch,
                                             (uint32_t)(sizeof(test_dispatch) / sizeof(test_dispatch[0])),
                                             &ping_count, &dup_name),
                    CS_EXISTS);

    // Duplicate opcode in a dispatch table.
    static const ipc_dispatch_entry_t dup_ops[] = {
        { .op = 5, .req_size = 0, .rep_size = 0, .handler = ping_handler },
        { .op = 5, .req_size = 0, .rep_size = 0, .handler = ping_handler },
    };
    ipc_cap_t dup_op = IPC_CAP_INVALID;
    TEST_CHECK_EQ_U(ctx, ipc_endpoint_create("ipc_test_dup_op", dup_ops, 2, NULL, &dup_op),
                    CS_EXISTS);

    // Invalid create arguments.
    ipc_cap_t bad = IPC_CAP_INVALID;
    TEST_CHECK_EQ_U(ctx, ipc_endpoint_create(NULL, test_dispatch, 1, NULL, &bad), CS_INVALIDARG);
    TEST_CHECK_EQ_U(ctx, ipc_endpoint_create("ipc_test_bad", NULL, 1, NULL, &bad), CS_INVALIDARG);
    TEST_CHECK_EQ_U(ctx, ipc_endpoint_create("ipc_test_bad", test_dispatch, 1, NULL, NULL), CS_INVALIDARG);
    TEST_CHECK_EQ_U(ctx, ipc_endpoint_create("ipc_test_bad", test_dispatch, 0, NULL, &bad), CS_INVALIDARG);
    TEST_CHECK_EQ_U(ctx, ipc_endpoint_create("ipc_test_bad", test_dispatch, IPC_MAX_OPS + 1, NULL, &bad),
                    CS_INVALIDARG);

    TEST_CHECK_EQ_U(ctx, ipc_cap_release(owner), CS_OK);
    TEST_CHECK_EQ_U(ctx, ipc_endpoint_lookup("ipc_test_reject", &unknown), CS_DNE);
}

static ipc_cap_t g_nested_inner_cap = IPC_CAP_INVALID;

static cs_error inner_double_handler(void *ctx, const void *req, uint32_t req_len, void *rep, uint32_t rep_len)
{
    (void)ctx;
    if (req_len != sizeof(uint64_t) || rep_len != sizeof(uint64_t))
        return CS_INVALIDARG;
    uint64_t v = 0;
    memcpy(&v, req, sizeof(v));
    v *= 2;
    memcpy(rep, &v, sizeof(v));
    return CS_OK;
}

static cs_error outer_nested_handler(void *ctx, const void *req, uint32_t req_len, void *rep, uint32_t rep_len)
{
    (void)ctx;
    if (req_len != sizeof(uint64_t) || rep_len != sizeof(uint64_t))
        return CS_INVALIDARG;

    uint64_t v = 0;
    uint64_t inner_out = 0;
    memcpy(&v, req, sizeof(v));

    // Re-enter IPC while the outer call's handler is running. This must not
    // deadlock, which proves no internal IPC lock is held across the handler.
    cs_error err = ipc_call(g_nested_inner_cap, 1, &v, sizeof(v), &inner_out, sizeof(inner_out));
    if (err != CS_OK)
        return err;

    uint64_t out = inner_out + 1;
    memcpy(rep, &out, sizeof(out));
    return CS_OK;
}

static const ipc_dispatch_entry_t inner_dispatch[] = {
    { .op = 1, .req_size = sizeof(uint64_t), .rep_size = sizeof(uint64_t), .handler = inner_double_handler },
};

static const ipc_dispatch_entry_t outer_dispatch[] = {
    { .op = 1, .req_size = sizeof(uint64_t), .rep_size = sizeof(uint64_t), .handler = outer_nested_handler },
};

static void test_nested_reentry(test_ctx_t *ctx)
{
    ipc_cap_t inner_owner = IPC_CAP_INVALID;
    ipc_cap_t outer_owner = IPC_CAP_INVALID;

    cs_error err = ipc_endpoint_create("ipc_test_nested_inner", inner_dispatch, 1, NULL, &inner_owner);
    TEST_CHECK_EQ_U(ctx, err, CS_OK);
    if (err != CS_OK)
        return;

    err = ipc_endpoint_lookup("ipc_test_nested_inner", &g_nested_inner_cap);
    TEST_CHECK_EQ_U(ctx, err, CS_OK);
    if (err != CS_OK) {
        ipc_cap_release(inner_owner);
        return;
    }

    err = ipc_endpoint_create("ipc_test_nested_outer", outer_dispatch, 1, NULL, &outer_owner);
    TEST_CHECK_EQ_U(ctx, err, CS_OK);
    if (err != CS_OK) {
        ipc_cap_release(g_nested_inner_cap);
        g_nested_inner_cap = IPC_CAP_INVALID;
        ipc_cap_release(inner_owner);
        return;
    }

    uint64_t req = 21;
    uint64_t out = 0;
    err = ipc_call(outer_owner, 1, &req, sizeof(req), &out, sizeof(out));
    TEST_CHECK_EQ_U(ctx, err, CS_OK);
    TEST_CHECK_EQ_U(ctx, out, 43);

    TEST_CHECK_EQ_U(ctx, ipc_cap_release(g_nested_inner_cap), CS_OK);
    g_nested_inner_cap = IPC_CAP_INVALID;
    TEST_CHECK_EQ_U(ctx, ipc_cap_release(outer_owner), CS_OK);
    TEST_CHECK_EQ_U(ctx, ipc_cap_release(inner_owner), CS_OK);
}


// ---- Generated dispatchgen interface test -----------------------------------
//
// Exercises the real generated header/source: server handlers are referenced
// through ipc_test_dispatch (emitted by dispatchgen), and the client calls go
// through the generated ipc_test_echo / ipc_test_add stubs.

cs_error ipc_test_handle_echo(void *ctx, const ipc_test_echo_req_t *req,
                              ipc_test_echo_rep_t *rep) {
    (void)ctx;
    if (req == NULL || rep == NULL)
        return CS_INVALIDARG;
    rep->echoed = req->value;
    return CS_OK;
}

cs_error ipc_test_handle_add(void *ctx, const ipc_test_add_req_t *req,
                             ipc_test_add_rep_t *rep) {
    (void)ctx;
    if (req == NULL || rep == NULL)
        return CS_INVALIDARG;
    rep->sum = req->a + req->b;
    return CS_OK;
}

static void test_generated_dispatch(test_ctx_t *ctx)
{
    ipc_cap_t owner = IPC_CAP_INVALID;
    ipc_cap_t client = IPC_CAP_INVALID;

    cs_error err = ipc_endpoint_create("ipc_test_generated", ipc_test_dispatch,
                                       IPC_TEST_DISPATCH_COUNT, NULL, &owner);
    TEST_CHECK_EQ_U(ctx, err, CS_OK);
    if (err != CS_OK)
        return;

    err = ipc_endpoint_lookup("ipc_test_generated", &client);
    TEST_CHECK_EQ_U(ctx, err, CS_OK);
    if (err != CS_OK) {
        ipc_cap_release(owner);
        return;
    }

    ipc_test_echo_req_t ereq = { .value = 0xDEADBEEFu };
    ipc_test_echo_rep_t erep = { .echoed = 0 };
    TEST_CHECK_EQ_U(ctx, ipc_test_echo(client, &ereq, &erep), CS_OK);
    TEST_CHECK_EQ_U(ctx, erep.echoed, ereq.value);

    ipc_test_add_req_t areq = { .a = 100, .b = 23 };
    ipc_test_add_rep_t arep = { .sum = 0 };
    TEST_CHECK_EQ_U(ctx, ipc_test_add(client, &areq, &arep), CS_OK);
    TEST_CHECK_EQ_U(ctx, arep.sum, 123);

    // Generated client stubs reject NULL request/reply pointers.
    TEST_CHECK_EQ_U(ctx, ipc_test_echo(client, NULL, &erep), CS_INVALIDARG);
    TEST_CHECK_EQ_U(ctx, ipc_test_add(client, &areq, NULL), CS_INVALIDARG);

    TEST_CHECK_EQ_U(ctx, ipc_cap_release(client), CS_OK);
    TEST_CHECK_EQ_U(ctx, ipc_cap_release(owner), CS_OK);
}

#define REGISTER(nm, func)                                          \
    do {                                                            \
        test_def_t t = {                                            \
            .suite = "SysIPC", .name = (nm), .fn = (func),          \
            .run = TEST_RUN_INLINE, .flags = TEST_FLAG_NONE,        \
        };                                                          \
        test_register(&t);                                          \
    } while (0)

void sysipc_register_tests(void)
{
    // Register unconditionally, like every other Sys* module: the runner gates
    // execution on cardinal.test mode, and registration must happen during
    // module_init before that mode flag is consumed.
    REGISTER("roundtrip", test_roundtrip);
    REGISTER("rejections", test_rejections);
    REGISTER("nested_reentry", test_nested_reentry);
    REGISTER("generated_dispatch", test_generated_dispatch);
}
