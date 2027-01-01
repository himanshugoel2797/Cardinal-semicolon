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
#include "crdt.h"
#include "ipc_test_iface.h"
#include "crdt_test_descriptor.h"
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
        (void)ipc_cap_release(owner);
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
    // A hand-written zero-reply entry is not a oneway dispatch entry.
    TEST_CHECK_EQ_U(ctx, ipc_call_oneway(owner, 3, NULL, 0), CS_INVALIDARG);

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
        (void)ipc_cap_release(inner_owner);
        return;
    }

    err = ipc_endpoint_create("ipc_test_nested_outer", outer_dispatch, 1, NULL, &outer_owner);
    TEST_CHECK_EQ_U(ctx, err, CS_OK);
    if (err != CS_OK) {
        (void)ipc_cap_release(g_nested_inner_cap);
        g_nested_inner_cap = IPC_CAP_INVALID;
        (void)ipc_cap_release(inner_owner);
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


// ---- Lifetime, exhaustion and diagnostics tests -----------------------------

#define TEST_MAX_ENDPOINTS 64
#define TEST_MAX_CAPS 64
#define TEST_INVALID_SENTINEL ((ipc_cap_t)0x123456789abcdef0ull)

static void make_test_name(char *buf, const char *prefix, uint32_t idx)
{
    size_t n = strlen(prefix);
    memcpy(buf, prefix, n);
    char digits[12];
    uint32_t d = 0;
    if (idx == 0) {
        digits[d++] = '0';
    } else {
        while (idx > 0) {
            digits[d++] = (char)('0' + (idx % 10));
            idx /= 10;
        }
    }
    while (d > 0)
        buf[n++] = digits[--d];
    buf[n] = '\0';
}

static void test_stale_generation(test_ctx_t *ctx)
{
    uint32_t base_live = ipc_live_endpoint_count();
    uint32_t base_caps = ipc_current_task_cap_count();
    ipc_cap_t owner = IPC_CAP_INVALID;
    ipc_cap_t old_client = IPC_CAP_INVALID;
    int ping_count = 0;

    cs_error err = ipc_endpoint_create("ipc_test_stale_gen", test_dispatch,
                                       (uint32_t)(sizeof(test_dispatch) / sizeof(test_dispatch[0])),
                                       &ping_count, &owner);
    TEST_CHECK_EQ_U(ctx, err, CS_OK);
    if (err != CS_OK)
        return;

    err = ipc_endpoint_lookup("ipc_test_stale_gen", &old_client);
    TEST_CHECK_EQ_U(ctx, err, CS_OK);
    if (err != CS_OK) {
        (void)ipc_cap_release(owner);
        return;
    }

    uint64_t v = 0x55aa55aaull;
    uint64_t out = 0;
    TEST_CHECK_EQ_U(ctx, ipc_call(old_client, 1, &v, sizeof(v), &out, sizeof(out)), CS_OK);

    // Releasing the owner destroys the endpoint and bumps its generation.
    TEST_CHECK_EQ_U(ctx, ipc_cap_release(owner), CS_OK);
    TEST_CHECK_EQ_U(ctx, ipc_call(old_client, 1, &v, sizeof(v), &out, sizeof(out)), CS_DNE);

    // Recreate the same endpoint name; the still-held old client cap must stay
    // stale even if the endpoint slot/name is reused.
    ipc_cap_t new_owner = IPC_CAP_INVALID;
    ipc_cap_t new_client = IPC_CAP_INVALID;
    err = ipc_endpoint_create("ipc_test_stale_gen", test_dispatch,
                              (uint32_t)(sizeof(test_dispatch) / sizeof(test_dispatch[0])),
                              &ping_count, &new_owner);
    TEST_CHECK_EQ_U(ctx, err, CS_OK);
    if (err != CS_OK) {
        (void)ipc_cap_release(old_client);
        return;
    }

    TEST_CHECK_EQ_U(ctx, ipc_call(old_client, 1, &v, sizeof(v), &out, sizeof(out)), CS_DNE);
    // old_client + new_owner are both held in the task table.
    TEST_CHECK_EQ_U(ctx, ipc_current_task_cap_count(), base_caps + 2);

    err = ipc_endpoint_lookup("ipc_test_stale_gen", &new_client);
    TEST_CHECK_EQ_U(ctx, err, CS_OK);
    if (err != CS_OK) {
        (void)ipc_cap_release(old_client);
        (void)ipc_cap_release(new_owner);
        return;
    }
    TEST_CHECK_EQ_U(ctx, ipc_call(new_client, 1, &v, sizeof(v), &out, sizeof(out)), CS_OK);
    TEST_CHECK_EQ_U(ctx, out, v);

    // The stale client cap can still be released independently.
    TEST_CHECK_EQ_U(ctx, ipc_cap_release(old_client), CS_OK);
    TEST_CHECK_EQ_U(ctx, ipc_cap_release(new_client), CS_OK);
    TEST_CHECK_EQ_U(ctx, ipc_cap_release(new_owner), CS_OK);
    TEST_CHECK_EQ_U(ctx, ipc_live_endpoint_count(), base_live);
    TEST_CHECK_EQ_U(ctx, ipc_current_task_cap_count(), base_caps);
}

static void test_cap_exhaustion(test_ctx_t *ctx)
{
    uint32_t base_caps = ipc_current_task_cap_count();
    ipc_cap_t owner = IPC_CAP_INVALID;

    cs_error err = ipc_endpoint_create("ipc_test_cap_exhaust", test_dispatch, 1, NULL, &owner);
    TEST_CHECK_EQ_U(ctx, err, CS_OK);
    if (err != CS_OK)
        return;

    ipc_cap_t clients[TEST_MAX_CAPS];
    uint32_t n = 0;
    ipc_cap_t extra = TEST_INVALID_SENTINEL;
    while (n < TEST_MAX_CAPS) {
        err = ipc_endpoint_lookup("ipc_test_cap_exhaust", &extra);
        if (err != CS_OK)
            break;
        TEST_CHECK_NE_U(ctx, extra, IPC_CAP_INVALID);
        clients[n++] = extra;
        extra = TEST_INVALID_SENTINEL;
    }

    // The task capability table is full; the failed lookup must leave out_cap
    // invalid and must not consume a slot.
    TEST_CHECK_EQ_U(ctx, err, CS_OUTOFMEM);
    TEST_CHECK_EQ_U(ctx, extra, IPC_CAP_INVALID);
    TEST_CHECK_EQ_U(ctx, ipc_current_task_cap_count(), TEST_MAX_CAPS);

    for (uint32_t i = 0; i < n; i++)
        TEST_CHECK_EQ_U(ctx, ipc_cap_release(clients[i]), CS_OK);
    TEST_CHECK_EQ_U(ctx, ipc_cap_release(owner), CS_OK);
    TEST_CHECK_EQ_U(ctx, ipc_current_task_cap_count(), base_caps);
}

static void test_endpoint_exhaustion(test_ctx_t *ctx)
{
    uint32_t base_live = ipc_live_endpoint_count();
    uint32_t base_caps = ipc_current_task_cap_count();
    ipc_cap_t owners[TEST_MAX_ENDPOINTS];
    uint32_t n = 0;
    char name[IPC_MAX_NAME];
    cs_error err = CS_OK;

    for (uint32_t i = 0; i < TEST_MAX_ENDPOINTS; i++) {
        make_test_name(name, "ipc_test_epfill_", i);
        ipc_cap_t cap = TEST_INVALID_SENTINEL;
        err = ipc_endpoint_create(name, test_dispatch, 1, NULL, &cap);
        if (err != CS_OK) {
            // Failed create must not leave a stale handle in out_cap.
            TEST_CHECK_EQ_U(ctx, cap, IPC_CAP_INVALID);
            break;
        }
        TEST_CHECK_NE_U(ctx, cap, IPC_CAP_INVALID);
        owners[n++] = cap;
    }

    TEST_CHECK_EQ_U(ctx, err, CS_OUTOFMEM);
    // In the normal case the endpoint table fills; if this task already held
    // caps, its cap table may fill first, but either limit reports OUTOFMEM.
    TEST_CHECK(ctx, ipc_live_endpoint_count() == TEST_MAX_ENDPOINTS ||
                     ipc_current_task_cap_count() == TEST_MAX_CAPS);

    for (uint32_t i = 0; i < n; i++)
        TEST_CHECK_EQ_U(ctx, ipc_cap_release(owners[i]), CS_OK);
    TEST_CHECK_EQ_U(ctx, ipc_live_endpoint_count(), base_live);
    TEST_CHECK_EQ_U(ctx, ipc_current_task_cap_count(), base_caps);
}

static void test_out_cap_invalid(test_ctx_t *ctx)
{
    ipc_cap_t cap = TEST_INVALID_SENTINEL;

    TEST_CHECK_EQ_U(ctx, ipc_endpoint_create(NULL, test_dispatch, 1, NULL, &cap), CS_INVALIDARG);
    TEST_CHECK_EQ_U(ctx, cap, IPC_CAP_INVALID);

    cap = TEST_INVALID_SENTINEL;
    TEST_CHECK_EQ_U(ctx, ipc_endpoint_create("ipc_test_outcap", NULL, 1, NULL, &cap), CS_INVALIDARG);
    TEST_CHECK_EQ_U(ctx, cap, IPC_CAP_INVALID);

    cap = TEST_INVALID_SENTINEL;
    TEST_CHECK_EQ_U(ctx, ipc_endpoint_create("ipc_test_outcap", test_dispatch, 0, NULL, &cap), CS_INVALIDARG);
    TEST_CHECK_EQ_U(ctx, cap, IPC_CAP_INVALID);

    cap = TEST_INVALID_SENTINEL;
    TEST_CHECK_EQ_U(ctx, ipc_endpoint_create("ipc_test_outcap", test_dispatch, IPC_MAX_OPS + 1, NULL, &cap),
                    CS_INVALIDARG);
    TEST_CHECK_EQ_U(ctx, cap, IPC_CAP_INVALID);

    char longname[IPC_MAX_NAME + 2];
    memset(longname, 'a', sizeof(longname) - 1);
    longname[sizeof(longname) - 1] = '\0';
    cap = TEST_INVALID_SENTINEL;
    TEST_CHECK_EQ_U(ctx, ipc_endpoint_create(longname, test_dispatch, 1, NULL, &cap), CS_INVALIDARG);
    TEST_CHECK_EQ_U(ctx, cap, IPC_CAP_INVALID);

    static const ipc_dispatch_entry_t dup_ops[] = {
        { .op = 7, .req_size = 0, .rep_size = 0, .handler = ping_handler },
        { .op = 7, .req_size = 0, .rep_size = 0, .handler = ping_handler },
    };
    cap = TEST_INVALID_SENTINEL;
    TEST_CHECK_EQ_U(ctx, ipc_endpoint_create("ipc_test_outcap", dup_ops, 2, NULL, &cap), CS_EXISTS);
    TEST_CHECK_EQ_U(ctx, cap, IPC_CAP_INVALID);

    static const ipc_dispatch_entry_t null_handler_ops[] = {
        { .op = 8, .req_size = 0, .rep_size = 0, .handler = NULL },
    };
    cap = TEST_INVALID_SENTINEL;
    TEST_CHECK_EQ_U(ctx, ipc_endpoint_create("ipc_test_outcap", null_handler_ops, 1, NULL, &cap),
                    CS_INVALIDARG);
    TEST_CHECK_EQ_U(ctx, cap, IPC_CAP_INVALID);

    // Duplicate endpoint name: create the first one, then fail the second.
    ipc_cap_t owner = IPC_CAP_INVALID;
    cs_error err = ipc_endpoint_create("ipc_test_outcap", test_dispatch, 1, NULL, &owner);
    TEST_CHECK_EQ_U(ctx, err, CS_OK);
    if (err == CS_OK) {
        cap = TEST_INVALID_SENTINEL;
        TEST_CHECK_EQ_U(ctx, ipc_endpoint_create("ipc_test_outcap", test_dispatch, 1, NULL, &cap), CS_EXISTS);
        TEST_CHECK_EQ_U(ctx, cap, IPC_CAP_INVALID);
        TEST_CHECK_EQ_U(ctx, ipc_cap_release(owner), CS_OK);
    }

    cap = TEST_INVALID_SENTINEL;
    TEST_CHECK_EQ_U(ctx, ipc_endpoint_lookup("ipc_test_missing_outcap", &cap), CS_DNE);
    TEST_CHECK_EQ_U(ctx, cap, IPC_CAP_INVALID);

    cap = TEST_INVALID_SENTINEL;
    TEST_CHECK_EQ_U(ctx, ipc_endpoint_lookup(longname, &cap), CS_DNE);
    TEST_CHECK_EQ_U(ctx, cap, IPC_CAP_INVALID);
}

static void test_diagnostics(test_ctx_t *ctx)
{
    uint32_t base_live = ipc_live_endpoint_count();
    uint32_t base_caps = ipc_current_task_cap_count();
    ipc_cap_t owner = IPC_CAP_INVALID;
    ipc_cap_t client = IPC_CAP_INVALID;

    cs_error err = ipc_endpoint_create("ipc_test_diag", test_dispatch, 1, NULL, &owner);
    TEST_CHECK_EQ_U(ctx, err, CS_OK);
    if (err != CS_OK)
        return;

    TEST_CHECK_EQ_U(ctx, ipc_live_endpoint_count(), base_live + 1);
    TEST_CHECK_EQ_U(ctx, ipc_current_task_cap_count(), base_caps + 1);

    err = ipc_endpoint_lookup("ipc_test_diag", &client);
    TEST_CHECK_EQ_U(ctx, err, CS_OK);
    if (err != CS_OK) {
        (void)ipc_cap_release(owner);
        return;
    }
    TEST_CHECK_EQ_U(ctx, ipc_live_endpoint_count(), base_live + 1);
    TEST_CHECK_EQ_U(ctx, ipc_current_task_cap_count(), base_caps + 2);

    TEST_CHECK_EQ_U(ctx, ipc_cap_release(client), CS_OK);
    TEST_CHECK_EQ_U(ctx, ipc_live_endpoint_count(), base_live + 1);
    TEST_CHECK_EQ_U(ctx, ipc_current_task_cap_count(), base_caps + 1);

    TEST_CHECK_EQ_U(ctx, ipc_cap_release(owner), CS_OK);
    TEST_CHECK_EQ_U(ctx, ipc_live_endpoint_count(), base_live);
    TEST_CHECK_EQ_U(ctx, ipc_current_task_cap_count(), base_caps);
}

static ipc_cap_t g_self_release_owner = IPC_CAP_INVALID;

static cs_error self_release_handler(void *ctx, const void *req, uint32_t req_len, void *rep, uint32_t rep_len)
{
    (void)ctx;
    (void)req;
    (void)rep;
    if (req_len != 0 || rep_len != 0)
        return CS_INVALIDARG;
    // Releasing the endpoint's own owner cap from inside its handler must not
    // deadlock waiting for itself; cleanup is deferred to the call epilogue.
    return ipc_cap_release(g_self_release_owner);
}

static const ipc_dispatch_entry_t self_release_dispatch[] = {
    { .op = 1, .req_size = 0, .rep_size = 0, .handler = self_release_handler },
};

static void test_self_release(test_ctx_t *ctx)
{
    uint32_t base_live = ipc_live_endpoint_count();
    uint32_t base_caps = ipc_current_task_cap_count();

    cs_error err = ipc_endpoint_create("ipc_test_self_release", self_release_dispatch, 1, NULL,
                                       &g_self_release_owner);
    TEST_CHECK_EQ_U(ctx, err, CS_OK);
    if (err != CS_OK)
        return;

    err = ipc_call(g_self_release_owner, 1, NULL, 0, NULL, 0);
    TEST_CHECK_EQ_U(ctx, err, CS_OK);
    TEST_CHECK_EQ_U(ctx, ipc_live_endpoint_count(), base_live);
    TEST_CHECK_EQ_U(ctx, ipc_current_task_cap_count(), base_caps);

    ipc_cap_t stale = TEST_INVALID_SENTINEL;
    TEST_CHECK_EQ_U(ctx, ipc_endpoint_lookup("ipc_test_self_release", &stale), CS_DNE);
    TEST_CHECK_EQ_U(ctx, stale, IPC_CAP_INVALID);
    g_self_release_owner = IPC_CAP_INVALID;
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

cs_error ipc_test_handle_cap_echo(void *ctx, const ipc_test_cap_echo_req_t *req,
                                  ipc_test_cap_echo_rep_t *rep) {
    (void)ctx;
    if (req == NULL || rep == NULL)
        return CS_INVALIDARG;
    rep->echoed = req->endpoint;
    rep->echoed_value = req->value;
    return CS_OK;
}

typedef struct notify_ctx {
    uint32_t count;
    uint32_t last;
} notify_ctx_t;

cs_error ipc_test_handle_notify(void *ctx, const ipc_test_notify_req_t *req) {
    if (ctx == NULL || req == NULL)
        return CS_INVALIDARG;
    notify_ctx_t *nc = (notify_ctx_t *)ctx;
    nc->count++;
    nc->last = req->value;
    return CS_OK;
}

static ipc_cap_t g_share_region_cap = IPC_CAP_INVALID;

cs_error ipc_test_handle_share_len(void *ctx, const ipc_test_share_len_req_t *req,
                                   ipc_test_share_len_rep_t *rep) {
    (void)ctx;
    if (req == NULL || rep == NULL)
        return CS_INVALIDARG;
    if (req->buf.len == 0) {
        rep->sum = 0;
        return CS_OK;
    }
    void *ptr = NULL;
    uint32_t rlen = 0;
    cs_error err = ipc_region_map(req->buf.cap, &ptr, &rlen);
    if (err != CS_OK || ptr == NULL || rlen < req->buf.len)
        return CS_INVALIDARG;
    uint8_t *bytes = (uint8_t *)ptr;
    uint32_t sum = 0;
    for (uint32_t i = 0; i < req->buf.len; i++)
        sum += bytes[i];
    rep->sum = sum;
    return CS_OK;
}

cs_error ipc_test_handle_share_out(void *ctx, const ipc_test_share_out_req_t *req,
                                   ipc_test_share_out_rep_t *rep) {
    (void)ctx;
    (void)req;
    if (rep == NULL)
        return CS_INVALIDARG;
    rep->data.cap = g_share_region_cap;
    rep->data.len = 128;
    rep->data.max_len = 128;
    return CS_OK;
}

cs_error ipc_test_handle_share_bad_out(void *ctx, const ipc_test_share_bad_out_req_t *req,
                                       ipc_test_share_bad_out_rep_t *rep) {
    (void)ctx;
    (void)req;
    if (rep == NULL)
        return CS_INVALIDARG;
    rep->data.cap = g_share_region_cap;
    rep->data.len = 129; // exceeds the IDL bound of 128
    rep->data.max_len = 129;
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
        (void)ipc_cap_release(owner);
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

    // Capability fields round-trip through the generated IDL structs; invalid
    // or stale embedded capability handles are rejected before the handler.
    TEST_CHECK_EQ_U(ctx, ipc_cap_is_valid(owner), 1);
    TEST_CHECK_EQ_U(ctx, ipc_cap_is_valid(client), 1);
    TEST_CHECK_EQ_U(ctx, ipc_cap_is_valid(IPC_CAP_INVALID), 0);
    ipc_test_cap_echo_req_t creq = { .endpoint = owner, .value = 0x1234u };
    ipc_test_cap_echo_rep_t crep = { .echoed = IPC_CAP_INVALID, .echoed_value = 0 };
    TEST_CHECK_EQ_U(ctx, ipc_test_cap_echo(client, &creq, &crep), CS_OK);
    TEST_CHECK_EQ_U(ctx, crep.echoed, owner);
    TEST_CHECK_EQ_U(ctx, crep.echoed_value, 0x1234u);
    creq.endpoint = (ipc_cap_t)0x123456789abcdef0ull;
    TEST_CHECK_EQ_U(ctx, ipc_test_cap_echo(client, &creq, &crep), CS_INVALIDARG);

    // Generated client stubs reject NULL request/reply pointers.
    TEST_CHECK_EQ_U(ctx, ipc_test_echo(client, NULL, &erep), CS_INVALIDARG);
    TEST_CHECK_EQ_U(ctx, ipc_test_add(client, &areq, NULL), CS_INVALIDARG);

    // Oneway dispatch has no reply struct; client stub rejects NULL req.
    notify_ctx_t nctx = { .count = 0, .last = 0 };
    ipc_cap_t notify_owner = IPC_CAP_INVALID;
    ipc_cap_t notify_client = IPC_CAP_INVALID;
    err = ipc_endpoint_create("ipc_test_notify_gen", ipc_test_dispatch,
                              IPC_TEST_DISPATCH_COUNT, &nctx, &notify_owner);
    TEST_CHECK_EQ_U(ctx, err, CS_OK);
    if (err == CS_OK) {
        err = ipc_endpoint_lookup("ipc_test_notify_gen", &notify_client);
        TEST_CHECK_EQ_U(ctx, err, CS_OK);
        if (err == CS_OK) {
            ipc_test_notify_req_t nreq = { .value = 77 };
            TEST_CHECK_EQ_U(ctx, ipc_test_notify(notify_client, &nreq), CS_OK);
            TEST_CHECK_EQ_U(ctx, nctx.count, 1);
            TEST_CHECK_EQ_U(ctx, nctx.last, 77);
            TEST_CHECK_EQ_U(ctx, ipc_test_notify(notify_client, NULL), CS_INVALIDARG);
            // A oneway dispatch entry is rejected by the reply-bearing call path.
            TEST_CHECK_EQ_U(ctx, ipc_call(notify_client, IPC_TEST_OP_NOTIFY, &nreq,
                                          sizeof(nreq), NULL, 0), CS_INVALIDARG);
            // Oneway call against a reply-bearing or non-oneway op is rejected.
            TEST_CHECK_EQ_U(ctx, ipc_call_oneway(notify_client, IPC_TEST_OP_ECHO, &ereq, sizeof(ereq)),
                            CS_INVALIDARG);
            TEST_CHECK_EQ_U(ctx, ipc_call_oneway(notify_client, IPC_TEST_OP_NOTIFY, NULL, sizeof(nreq)),
                            CS_INVALIDARG);
            TEST_CHECK_EQ_U(ctx, ipc_call_oneway(notify_client, IPC_TEST_OP_NOTIFY, &nreq, sizeof(nreq) - 1),
                            CS_INVALIDARG);
            TEST_CHECK_EQ_U(ctx, ipc_cap_release(notify_client), CS_OK);
        }
        TEST_CHECK_EQ_U(ctx, ipc_cap_release(notify_owner), CS_OK);
    }

    // Shared-memory region capability: allocate, map, use as shared buffer.
    ipc_cap_t region = IPC_CAP_INVALID;
    cs_error rerr = ipc_region_create(4096, &region);
    TEST_CHECK_EQ_U(ctx, rerr, CS_OK);
    TEST_CHECK_EQ_U(ctx, ipc_cap_is_valid(region), 1);
    TEST_CHECK_EQ_U(ctx, ipc_region_cap_validate(region, 4096), 1);
    TEST_CHECK_EQ_U(ctx, ipc_region_cap_validate(region, 4097), 0);
    TEST_CHECK_EQ_U(ctx, ipc_region_cap_validate(IPC_CAP_INVALID, 1), 0);
    void *rptr = NULL;
    uint32_t rlen = 0;
    TEST_CHECK_EQ_U(ctx, ipc_region_map(region, &rptr, &rlen), CS_OK);
    TEST_CHECK_EQ_U(ctx, rlen, 4096);
    TEST_CHECK(ctx, rptr != NULL);
    if (rptr != NULL) {
        uint8_t *rb = (uint8_t *)rptr;
        for (int i = 0; i < 12; i++)
            rb[i] = (uint8_t)(i + 1);
        TEST_CHECK_EQ_U(ctx, rb[11], 12);
    }
    g_share_region_cap = region;

    // Shared-buffer bounds and region capability are enforced by the wrappers.
    ipc_test_share_len_req_t sreq;
    memset(&sreq, 0, sizeof(sreq));
    sreq.buf.cap = region;
    sreq.buf.len = 12;
    sreq.buf.max_len = 64;
    ipc_test_share_len_rep_t srep = { .sum = 0 };
    TEST_CHECK_EQ_U(ctx, ipc_test_share_len(client, &sreq, &srep), CS_OK);
    TEST_CHECK_EQ_U(ctx, srep.sum, 78); // 1+2+...+12
    sreq.buf.len = 65;
    TEST_CHECK_EQ_U(ctx, ipc_test_share_len(client, &sreq, &srep), CS_INVALIDARG);
    sreq.buf.len = 1;
    sreq.buf.max_len = 65;
    TEST_CHECK_EQ_U(ctx, ipc_test_share_len(client, &sreq, &srep), CS_INVALIDARG);
    sreq.buf.len = 10;
    sreq.buf.max_len = 5;
    TEST_CHECK_EQ_U(ctx, ipc_test_share_len(client, &sreq, &srep), CS_INVALIDARG);
    sreq.buf.len = 1;
    sreq.buf.max_len = 64;
    sreq.buf.cap = IPC_CAP_INVALID;
    TEST_CHECK_EQ_U(ctx, ipc_test_share_len(client, &sreq, &srep), CS_INVALIDARG);
    sreq.buf.cap = client; // endpoint cap is not a region capability
    TEST_CHECK_EQ_U(ctx, ipc_test_share_len(client, &sreq, &srep), CS_INVALIDARG);
    sreq.buf.cap = region;
    sreq.buf.len = 0;
    sreq.buf.max_len = 0;
    TEST_CHECK_EQ_U(ctx, ipc_test_share_len(client, &sreq, &srep), CS_OK);

    ipc_test_share_out_req_t oreq;
    memset(&oreq, 0, sizeof(oreq));
    ipc_test_share_out_rep_t orep;
    memset(&orep, 0, sizeof(orep));
    TEST_CHECK_EQ_U(ctx, ipc_test_share_out(client, &oreq, &orep), CS_OK);
    TEST_CHECK_EQ_U(ctx, orep.data.len, 128);
    TEST_CHECK_EQ_U(ctx, orep.data.max_len, 128);
    TEST_CHECK_EQ_U(ctx, orep.data.cap, region);

    ipc_test_share_bad_out_req_t boreq;
    memset(&boreq, 0, sizeof(boreq));
    ipc_test_share_bad_out_rep_t borep;
    memset(&borep, 0, sizeof(borep));
    TEST_CHECK_EQ_U(ctx, ipc_test_share_bad_out(client, &boreq, &borep), CS_INVALIDARG);

    // Region release invalidates all handles and frees the mapping.
    TEST_CHECK_EQ_U(ctx, ipc_cap_release(region), CS_OK);
    TEST_CHECK_EQ_U(ctx, ipc_cap_is_valid(region), 0);
    TEST_CHECK_EQ_U(ctx, ipc_region_cap_validate(region, 1), 0);
    TEST_CHECK_EQ_U(ctx, ipc_region_map(region, &rptr, &rlen), CS_DNE);
    g_share_region_cap = IPC_CAP_INVALID;
    ipc_cap_t bad_region = IPC_CAP_INVALID;
    TEST_CHECK_EQ_U(ctx, ipc_region_create(0, &bad_region), CS_INVALIDARG);
    TEST_CHECK_EQ_U(ctx, bad_region, IPC_CAP_INVALID);
    TEST_CHECK_EQ_U(ctx, ipc_region_create(4096, NULL), CS_INVALIDARG);
    TEST_CHECK_EQ_U(ctx, ipc_region_map(client, &rptr, &rlen), CS_TYPEMISMATCH);

    TEST_CHECK_EQ_U(ctx, ipc_cap_release(client), CS_OK);
    TEST_CHECK_EQ_U(ctx, ipc_cap_is_valid(client), 0);
    TEST_CHECK_EQ_U(ctx, ipc_cap_release(owner), CS_OK);
    TEST_CHECK_EQ_U(ctx, ipc_cap_is_valid(owner), 0);
}

static void test_crdt_descriptor(test_ctx_t *ctx)
{
    crdt_info_t info;
    memset(&info, 0, sizeof(info));
    TEST_CHECK_EQ_U(ctx, crdt_validate(crdt_test_cardinal_types,
                                       crdt_test_cardinal_types_len, &info), CS_OK);
    TEST_CHECK_EQ_U(ctx, info.schema_hash, CRDT_TEST_SCHEMA_HASH);
    TEST_CHECK_EQ_U(ctx, info.ninterfaces, 1);
    uint64_t ihash = 0;
    uint32_t iops = 0;
    TEST_CHECK_EQ_U(ctx, crdt_find_interface(crdt_test_cardinal_types,
                                             crdt_test_cardinal_types_len,
                                             "Storage", &ihash, &iops), CS_OK);
    TEST_CHECK_EQ_U(ctx, ihash, CRDT_TEST_IFACE_STORAGE_HASH);
    TEST_CHECK_EQ_U(ctx, iops, CRDT_TEST_IFACE_STORAGE_OPS);
    TEST_CHECK(ctx, crdt_interface_compatible(crdt_test_cardinal_types,
                                              crdt_test_cardinal_types_len,
                                              crdt_test_cardinal_types,
                                              crdt_test_cardinal_types_len, "Storage"));
    TEST_CHECK_EQ_U(ctx, crdt_find_interface(crdt_test_cardinal_types,
                                             crdt_test_cardinal_types_len,
                                             "Missing", NULL, NULL), CS_DNE);
    uint8_t bad[32];
    memcpy(bad, crdt_test_cardinal_types, sizeof(bad));
    bad[10] ^= 0x01;
    TEST_CHECK(ctx, crdt_validate(bad, sizeof(bad), NULL) != CS_OK);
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
    REGISTER("stale_generation", test_stale_generation);
    REGISTER("cap_exhaustion", test_cap_exhaustion);
    REGISTER("endpoint_exhaustion", test_endpoint_exhaustion);
    REGISTER("out_cap_invalid", test_out_cap_invalid);
    REGISTER("diagnostics", test_diagnostics);
    REGISTER("self_release", test_self_release);
    REGISTER("generated_dispatch", test_generated_dispatch);
    REGISTER("crdt_descriptor", test_crdt_descriptor);
}
