// Copyright (c) 2026 Himanshu Goel
//
// This software is released under the MIT License.
// https://opensource.org/licenses/MIT

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include <types.h>
#include <cardinal/local_spinlock.h>

#include "ipc.h"
#include "SysTaskMgr/task.h"

#define IPC_MAX_ENDPOINTS 64
#define IPC_MAX_CAPS_PER_TASK 64
#define IPC_MAX_TASKS 1024

typedef struct {
    bool live;
    uint64_t generation;
    char name[IPC_MAX_NAME];
    const ipc_dispatch_entry_t *dispatch;
    uint32_t count;
    void *ctx;
} ipc_endpoint_t;

typedef struct {
    bool in_use;
    ipc_cap_t handle;
    uint32_t endpoint_idx;
    uint64_t generation;
    bool is_owner;
} ipc_cap_entry_t;

typedef struct {
    ipc_cap_entry_t caps[IPC_MAX_CAPS_PER_TASK];
} ipc_task_caps_t;

static ipc_endpoint_t endpoints[IPC_MAX_ENDPOINTS];
static ipc_task_caps_t *task_caps[IPC_MAX_TASKS];
static int ipc_lock = 0;
static uint64_t next_handle = 1;

static bool task_id_valid(cs_id tid)
{
    return tid != 0 && tid < IPC_MAX_TASKS;
}

// Caller must hold ipc_lock.
static ipc_task_caps_t *get_task_caps_locked(cs_id tid, bool create)
{
    if (!task_id_valid(tid))
        return NULL;

    if (task_caps[tid] == NULL && create) {
        task_caps[tid] = (ipc_task_caps_t *)malloc(sizeof(ipc_task_caps_t));
        if (task_caps[tid] != NULL)
            memset(task_caps[tid], 0, sizeof(ipc_task_caps_t));
    }
    return task_caps[tid];
}

// Caller must hold ipc_lock.
static ipc_cap_entry_t *find_cap_entry_locked(ipc_task_caps_t *tbl, ipc_cap_t cap)
{
    if (tbl == NULL || cap == IPC_CAP_INVALID)
        return NULL;

    for (uint32_t i = 0; i < IPC_MAX_CAPS_PER_TASK; i++) {
        if (tbl->caps[i].in_use && tbl->caps[i].handle == cap)
            return &tbl->caps[i];
    }
    return NULL;
}

// Caller must hold ipc_lock.
static ipc_cap_entry_t *find_free_cap_entry_locked(ipc_task_caps_t *tbl)
{
    if (tbl == NULL)
        return NULL;

    for (uint32_t i = 0; i < IPC_MAX_CAPS_PER_TASK; i++) {
        if (!tbl->caps[i].in_use)
            return &tbl->caps[i];
    }
    return NULL;
}

// Caller must hold ipc_lock.
static ipc_cap_t alloc_handle_locked(void)
{
    ipc_cap_t h = next_handle++;
    if (h == IPC_CAP_INVALID)
        h = next_handle++;
    return h;
}

cs_error ipc_endpoint_create(const char *name, const ipc_dispatch_entry_t *dispatch, uint32_t count, void *ctx, ipc_cap_t *out_cap)
{
    if (name == NULL || dispatch == NULL || out_cap == NULL)
        return CS_INVALIDARG;
    if (count == 0 || count > IPC_MAX_OPS)
        return CS_INVALIDARG;
    if (strlen(name) >= IPC_MAX_NAME)
        return CS_INVALIDARG;

    for (uint32_t i = 0; i < count; i++) {
        if (dispatch[i].handler == NULL)
            return CS_INVALIDARG;
        for (uint32_t j = i + 1; j < count; j++) {
            if (dispatch[i].op == dispatch[j].op)
                return CS_EXISTS;
        }
    }

    cs_id tid = task_current();
    if (tid == 0)
        return CS_INVALIDARG;
    if (!task_id_valid(tid))
        return CS_OUTOFMEM;

    local_spinlock_lock(&ipc_lock);

    for (uint32_t i = 0; i < IPC_MAX_ENDPOINTS; i++) {
        if (endpoints[i].live && strcmp(endpoints[i].name, name) == 0) {
            local_spinlock_unlock(&ipc_lock);
            return CS_EXISTS;
        }
    }

    uint32_t ep_idx = IPC_MAX_ENDPOINTS;
    for (uint32_t i = 0; i < IPC_MAX_ENDPOINTS; i++) {
        if (!endpoints[i].live) {
            ep_idx = i;
            break;
        }
    }
    if (ep_idx == IPC_MAX_ENDPOINTS) {
        local_spinlock_unlock(&ipc_lock);
        return CS_OUTOFMEM;
    }

    ipc_task_caps_t *tbl = get_task_caps_locked(tid, true);
    if (tbl == NULL) {
        local_spinlock_unlock(&ipc_lock);
        return CS_OUTOFMEM;
    }

    ipc_cap_entry_t *cap_entry = find_free_cap_entry_locked(tbl);
    if (cap_entry == NULL) {
        local_spinlock_unlock(&ipc_lock);
        return CS_OUTOFMEM;
    }

    ipc_endpoint_t *ep = &endpoints[ep_idx];
    ep->generation++;
    ep->live = true;
    strncpy(ep->name, name, IPC_MAX_NAME - 1);
    ep->name[IPC_MAX_NAME - 1] = '\0';
    ep->dispatch = dispatch;
    ep->count = count;
    ep->ctx = ctx;

    ipc_cap_t handle = alloc_handle_locked();
    cap_entry->in_use = true;
    cap_entry->handle = handle;
    cap_entry->endpoint_idx = ep_idx;
    cap_entry->generation = ep->generation;
    cap_entry->is_owner = true;

    *out_cap = handle;
    local_spinlock_unlock(&ipc_lock);
    return CS_OK;
}

cs_error ipc_endpoint_lookup(const char *name, ipc_cap_t *out_cap)
{
    if (name == NULL || out_cap == NULL)
        return CS_INVALIDARG;

    cs_id tid = task_current();
    if (!task_id_valid(tid))
        return CS_DNE;

    if (strlen(name) >= IPC_MAX_NAME)
        return CS_DNE;

    local_spinlock_lock(&ipc_lock);

    uint32_t ep_idx = IPC_MAX_ENDPOINTS;
    for (uint32_t i = 0; i < IPC_MAX_ENDPOINTS; i++) {
        if (endpoints[i].live && strcmp(endpoints[i].name, name) == 0) {
            ep_idx = i;
            break;
        }
    }
    if (ep_idx == IPC_MAX_ENDPOINTS) {
        local_spinlock_unlock(&ipc_lock);
        return CS_DNE;
    }

    ipc_task_caps_t *tbl = get_task_caps_locked(tid, true);
    if (tbl == NULL) {
        local_spinlock_unlock(&ipc_lock);
        return CS_OUTOFMEM;
    }

    ipc_cap_entry_t *cap_entry = find_free_cap_entry_locked(tbl);
    if (cap_entry == NULL) {
        local_spinlock_unlock(&ipc_lock);
        return CS_OUTOFMEM;
    }

    ipc_endpoint_t *ep = &endpoints[ep_idx];
    ipc_cap_t handle = alloc_handle_locked();
    cap_entry->in_use = true;
    cap_entry->handle = handle;
    cap_entry->endpoint_idx = ep_idx;
    cap_entry->generation = ep->generation;
    cap_entry->is_owner = false;

    *out_cap = handle;
    local_spinlock_unlock(&ipc_lock);
    return CS_OK;
}

cs_error ipc_call(ipc_cap_t cap, uint32_t op, const void *req, uint32_t req_len, void *rep, uint32_t rep_len)
{
    if (cap == IPC_CAP_INVALID)
        return CS_DNE;

    cs_id tid = task_current();
    if (!task_id_valid(tid))
        return CS_DNE;

    ipc_handler_fn handler = NULL;
    void *ctx = NULL;

    local_spinlock_lock(&ipc_lock);

    ipc_task_caps_t *tbl = get_task_caps_locked(tid, false);
    ipc_cap_entry_t *cap_entry = find_cap_entry_locked(tbl, cap);
    if (cap_entry == NULL) {
        local_spinlock_unlock(&ipc_lock);
        return CS_DNE;
    }

    if (cap_entry->endpoint_idx >= IPC_MAX_ENDPOINTS) {
        local_spinlock_unlock(&ipc_lock);
        return CS_DNE;
    }

    ipc_endpoint_t *ep = &endpoints[cap_entry->endpoint_idx];
    if (!ep->live || ep->generation != cap_entry->generation) {
        local_spinlock_unlock(&ipc_lock);
        return CS_DNE;
    }

    const ipc_dispatch_entry_t *entry = NULL;
    for (uint32_t i = 0; i < ep->count; i++) {
        if (ep->dispatch[i].op == op) {
            entry = &ep->dispatch[i];
            break;
        }
    }
    if (entry == NULL) {
        local_spinlock_unlock(&ipc_lock);
        return CS_DNE;
    }

    if (entry->req_size != req_len || entry->rep_size != rep_len) {
        local_spinlock_unlock(&ipc_lock);
        return CS_INVALIDARG;
    }

    handler = entry->handler;
    ctx = ep->ctx;

    local_spinlock_unlock(&ipc_lock);

    if (req == NULL && req_len > 0)
        return CS_INVALIDARG;
    if (rep == NULL && rep_len > 0)
        return CS_INVALIDARG;

    return handler(ctx, req, req_len, rep, rep_len);
}

cs_error ipc_cap_release(ipc_cap_t cap)
{
    if (cap == IPC_CAP_INVALID)
        return CS_DNE;

    cs_id tid = task_current();
    if (!task_id_valid(tid))
        return CS_DNE;

    local_spinlock_lock(&ipc_lock);

    ipc_task_caps_t *tbl = get_task_caps_locked(tid, false);
    ipc_cap_entry_t *cap_entry = find_cap_entry_locked(tbl, cap);
    if (cap_entry == NULL) {
        local_spinlock_unlock(&ipc_lock);
        return CS_DNE;
    }

    uint32_t ep_idx = cap_entry->endpoint_idx;
    uint64_t gen = cap_entry->generation;
    bool is_owner = cap_entry->is_owner;

    cap_entry->in_use = false;
    cap_entry->handle = IPC_CAP_INVALID;
    cap_entry->endpoint_idx = 0;
    cap_entry->generation = 0;
    cap_entry->is_owner = false;

    if (is_owner && ep_idx < IPC_MAX_ENDPOINTS) {
        ipc_endpoint_t *ep = &endpoints[ep_idx];
        if (ep->live && ep->generation == gen) {
            ep->live = false;
            ep->generation++;
            ep->name[0] = '\0';
            ep->dispatch = NULL;
            ep->count = 0;
            ep->ctx = NULL;
        }
    }

    local_spinlock_unlock(&ipc_lock);
    return CS_OK;
}

uint32_t ipc_live_endpoint_count(void)
{
    uint32_t count = 0;
    local_spinlock_lock(&ipc_lock);
    for (uint32_t i = 0; i < IPC_MAX_ENDPOINTS; i++) {
        if (endpoints[i].live)
            count++;
    }
    local_spinlock_unlock(&ipc_lock);
    return count;
}

uint32_t ipc_current_task_cap_count(void)
{
    cs_id tid = task_current();
    if (!task_id_valid(tid))
        return 0;

    uint32_t count = 0;
    local_spinlock_lock(&ipc_lock);
    ipc_task_caps_t *tbl = get_task_caps_locked(tid, false);
    if (tbl != NULL) {
        for (uint32_t i = 0; i < IPC_MAX_CAPS_PER_TASK; i++) {
            if (tbl->caps[i].in_use)
                count++;
        }
    }
    local_spinlock_unlock(&ipc_lock);
    return count;
}

void sysipc_register_tests(void);

int module_init()
{
    memset(endpoints, 0, sizeof(endpoints));
    for (uint32_t i = 0; i < IPC_MAX_TASKS; i++)
        task_caps[i] = NULL;
    next_handle = 1;
    ipc_lock = 0;

    sysipc_register_tests();
    return 0;
}
