// Copyright (c) 2026 Himanshu Goel
//
// This software is released under the MIT License.
// https://opensource.org/licenses/MIT

#ifndef CARDINAL_SYSIPC_H
#define CARDINAL_SYSIPC_H

#include <stdint.h>
#include <cardinal/cs_error.h>

// Capability-based synchronous IPC core.
//
// Endpoints are named, globally registered dispatch tables. A capability is an
// opaque nonzero handle owned by a task (task_current()). Capability handles are
// validated against both the owning task's table and the endpoint's generation
// counter, so handles to released endpoints (or handles released by the task)
// are rejected as stale.
//
// Lifetime / current limitations:
//   - Endpoint tables are bounded (64 live endpoints).
//   - Each task has a bounded capability table (64 caps), keyed by task id in a
//     fixed table covering ids 1..1023. Tables are allocated lazily and are not
//     reclaimed when a task exits (task ids are never reused).
//   - The capability returned by ipc_endpoint_create() is the server's owner
//     capability. Releasing it destroys the endpoint; all other capabilities to
//     that endpoint become stale. Client capabilities only release their own
//     table slot.
//   - Names are limited to IPC_MAX_NAME-1 characters; dispatch tables and ctx
//     must remain valid for the endpoint's lifetime.

typedef uint64_t ipc_cap_t;
#define IPC_CAP_INVALID ((ipc_cap_t)0)
#define IPC_MAX_OPS 256

#define IPC_MAX_NAME 64

typedef cs_error (*ipc_handler_fn)(void *ctx, const void *req, uint32_t req_len, void *rep, uint32_t rep_len);
typedef struct {
    uint32_t op;
    uint32_t req_size;
    uint32_t rep_size;
    ipc_handler_fn handler;
} ipc_dispatch_entry_t;

// Create an endpoint named `name` with a dispatch table of `count` entries.
// Registers the endpoint globally and returns a capability handle to the
// calling task (task_current() from SysTaskMgr/task.h). The dispatch table and
// ctx pointer must stay valid for the lifetime of the endpoint.
cs_error ipc_endpoint_create(const char *name, const ipc_dispatch_entry_t *dispatch, uint32_t count, void *ctx, ipc_cap_t *out_cap);

// Look up an endpoint by name and grant a capability handle to the calling task.
cs_error ipc_endpoint_lookup(const char *name, ipc_cap_t *out_cap);

// Synchronous IPC call: validates cap is owned by current task and refers to a
// live endpoint, validates op exists and req/rep lengths match the dispatch
// entry exactly, then invokes the handler (without holding internal locks).
// Returns handler's cs_error, or CS_INVALIDARG/CS_DNE on bad cap/op/size.
cs_error ipc_call(ipc_cap_t cap, uint32_t op, const void *req, uint32_t req_len, void *rep, uint32_t rep_len);

// Release a capability from the calling task's capability table. Endpoint stays
// alive while the server holds it / until released. Returns CS_OK or CS_DNE.
cs_error ipc_cap_release(ipc_cap_t cap);

// Optional diagnostics useful for tests/debug: number of live endpoints and
// caps for current task.
uint32_t ipc_live_endpoint_count(void);
uint32_t ipc_current_task_cap_count(void);

#endif
