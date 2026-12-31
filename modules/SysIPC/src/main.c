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
#include "SysVirtualMemory/vmem.h"
#include "SysPhysicalMemory/phys_mem.h"

#define IPC_MAX_ENDPOINTS 64
#define IPC_MAX_REGIONS 32
#define IPC_MAX_CAPS_PER_TASK 64
#define IPC_MAX_TASKS 1024
#define IPC_PAGE_SIZE 4096u
#define IPC_MAX_REGION_SIZE (16u * 1024u * 1024u)
#define IPC_CAP_KIND_ENDPOINT 1u
#define IPC_CAP_KIND_REGION 2u

typedef struct ipc_call_frame {
    uint32_t endpoint_idx;
    uint64_t generation;
    struct ipc_call_frame *prev;
} ipc_call_frame_t;

typedef struct {
    bool live;
    uint64_t generation;
    char name[IPC_MAX_NAME];
    const ipc_dispatch_entry_t *dispatch;
    uint32_t count;
    void *ctx;
    // Number of ipc_call() invocations currently executing this endpoint's
    // handler. A dead endpoint with inflight > 0 keeps dispatch/ctx alive and
    // is not reused until the last call drains.
    uint32_t inflight;
} ipc_endpoint_t;

typedef struct {
    bool live;
    uint64_t generation;
    uintptr_t phys;
    size_t size;
    void *kva;
} ipc_region_t;

typedef struct {
    bool in_use;
    ipc_cap_t handle;
    uint32_t kind; // IPC_CAP_KIND_ENDPOINT or IPC_CAP_KIND_REGION
    uint32_t endpoint_idx; // endpoint index or region index depending on kind
    uint64_t generation;
    bool is_owner;
} ipc_cap_entry_t;

typedef struct {
    ipc_cap_entry_t caps[IPC_MAX_CAPS_PER_TASK];
    // Active ipc_call() frames for this task, linked through stack-local frame
    // nodes. Used to detect a handler releasing its own endpoint (which cannot
    // wait for itself to drain).
    ipc_call_frame_t *call_stack;
} ipc_task_caps_t;

static ipc_endpoint_t endpoints[IPC_MAX_ENDPOINTS];
static ipc_region_t regions[IPC_MAX_REGIONS];
static ipc_task_caps_t *task_caps[IPC_MAX_TASKS];
static int ipc_lock = 0;
static uint64_t next_handle = 1;

static bool task_id_valid(cs_id tid)
{
    return tid != 0 && tid < IPC_MAX_TASKS;
}

// All ipc_lock critical sections run with interrupts disabled so a timer tick
// on the same core can never try to reacquire ipc_lock and self-deadlock.
static int ipc_lock_acquire(void)
{
    int irq_state = cli();
    local_spinlock_lock(&ipc_lock);
    return irq_state;
}

static void ipc_lock_release(int irq_state)
{
    local_spinlock_unlock(&ipc_lock);
    sti(irq_state);
}

// Caller must hold ipc_lock. Task capability tables are prepared by
// ensure_task_caps() outside the lock; no allocation happens under ipc_lock.
static ipc_task_caps_t *get_task_caps_locked(cs_id tid)
{
    if (!task_id_valid(tid))
        return NULL;
    return task_caps[tid];
}

// Return the task's capability table, allocating and installing it if needed.
// Allocation and the losing-race free both happen outside ipc_lock.
static ipc_task_caps_t *ensure_task_caps(cs_id tid)
{
    if (!task_id_valid(tid))
        return NULL;

    int irq_state = ipc_lock_acquire();
    ipc_task_caps_t *tbl = task_caps[tid];
    ipc_lock_release(irq_state);
    if (tbl != NULL)
        return tbl;

    ipc_task_caps_t *fresh = (ipc_task_caps_t *)malloc(sizeof(ipc_task_caps_t));
    if (fresh == NULL)
        return NULL;
    memset(fresh, 0, sizeof(ipc_task_caps_t));

    irq_state = ipc_lock_acquire();
    if (task_caps[tid] == NULL) {
        task_caps[tid] = fresh;
        tbl = fresh;
        fresh = NULL;
    } else {
        tbl = task_caps[tid];
    }
    ipc_lock_release(irq_state);

    if (fresh != NULL)
        free(fresh);
    return tbl;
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
    ipc_cap_t h = (ipc_cap_t)next_handle++;
    if (h == IPC_CAP_INVALID)
        h = (ipc_cap_t)next_handle++;
    return h;
}

// Caller must hold ipc_lock. Clear the endpoint's server-visible fields once no
// call can be running against it.
static void clear_dead_endpoint_locked(ipc_endpoint_t *ep)
{
    ep->name[0] = '\0';
    ep->dispatch = NULL;
    ep->count = 0;
    ep->ctx = NULL;
}

cs_error ipc_endpoint_create(const char *name, const ipc_dispatch_entry_t *dispatch, uint32_t count, void *ctx, ipc_cap_t *out_cap)
{
    if (out_cap == NULL)
        return CS_INVALIDARG;
    *out_cap = IPC_CAP_INVALID;
    if (name == NULL || dispatch == NULL)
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

    ipc_task_caps_t *tbl = ensure_task_caps(tid);
    if (tbl == NULL)
        return CS_OUTOFMEM;

    int irq_state = ipc_lock_acquire();

    for (uint32_t i = 0; i < IPC_MAX_ENDPOINTS; i++) {
        if (endpoints[i].live && strcmp(endpoints[i].name, name) == 0) {
            ipc_lock_release(irq_state);
            return CS_EXISTS;
        }
    }

    uint32_t ep_idx = IPC_MAX_ENDPOINTS;
    for (uint32_t i = 0; i < IPC_MAX_ENDPOINTS; i++) {
        // A dead endpoint that still has in-flight handlers keeps its slot
        // pinned until the last handler returns and its ctx can be dropped.
        if (!endpoints[i].live && endpoints[i].inflight == 0) {
            ep_idx = i;
            break;
        }
    }
    if (ep_idx == IPC_MAX_ENDPOINTS) {
        ipc_lock_release(irq_state);
        return CS_OUTOFMEM;
    }

    ipc_cap_entry_t *cap_entry = find_free_cap_entry_locked(tbl);
    if (cap_entry == NULL) {
        ipc_lock_release(irq_state);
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
    ep->inflight = 0;

    ipc_cap_t handle = alloc_handle_locked();
    cap_entry->in_use = true;
    cap_entry->handle = handle;
    cap_entry->kind = IPC_CAP_KIND_ENDPOINT;
    cap_entry->endpoint_idx = ep_idx;
    cap_entry->generation = ep->generation;
    cap_entry->is_owner = true;

    *out_cap = handle;
    ipc_lock_release(irq_state);
    return CS_OK;
}

cs_error ipc_endpoint_lookup(const char *name, ipc_cap_t *out_cap)
{
    if (out_cap == NULL)
        return CS_INVALIDARG;
    *out_cap = IPC_CAP_INVALID;
    if (name == NULL)
        return CS_INVALIDARG;

    cs_id tid = task_current();
    if (!task_id_valid(tid))
        return CS_DNE;

    if (strlen(name) >= IPC_MAX_NAME)
        return CS_DNE;

    ipc_task_caps_t *tbl = ensure_task_caps(tid);
    if (tbl == NULL)
        return CS_OUTOFMEM;

    int irq_state = ipc_lock_acquire();

    uint32_t ep_idx = IPC_MAX_ENDPOINTS;
    for (uint32_t i = 0; i < IPC_MAX_ENDPOINTS; i++) {
        if (endpoints[i].live && strcmp(endpoints[i].name, name) == 0) {
            ep_idx = i;
            break;
        }
    }
    if (ep_idx == IPC_MAX_ENDPOINTS) {
        ipc_lock_release(irq_state);
        return CS_DNE;
    }

    ipc_cap_entry_t *cap_entry = find_free_cap_entry_locked(tbl);
    if (cap_entry == NULL) {
        ipc_lock_release(irq_state);
        return CS_OUTOFMEM;
    }

    ipc_endpoint_t *ep = &endpoints[ep_idx];
    ipc_cap_t handle = alloc_handle_locked();
    cap_entry->in_use = true;
    cap_entry->handle = handle;
    cap_entry->kind = IPC_CAP_KIND_ENDPOINT;
    cap_entry->endpoint_idx = ep_idx;
    cap_entry->generation = ep->generation;
    cap_entry->is_owner = false;

    *out_cap = handle;
    ipc_lock_release(irq_state);
    return CS_OK;
}

static cs_error ipc_call_internal(ipc_cap_t cap, uint32_t op, const void *req,
                                  uint32_t req_len, void *rep, uint32_t rep_len,
                                  bool oneway)
{
    if (cap == IPC_CAP_INVALID)
        return CS_DNE;

    cs_id tid = task_current();
    if (!task_id_valid(tid))
        return CS_DNE;

    ipc_call_frame_t frame;
    ipc_handler_fn handler = NULL;
    void *ctx = NULL;
    uint32_t ep_idx = 0;

    int irq_state = ipc_lock_acquire();

    ipc_task_caps_t *tbl = get_task_caps_locked(tid);
    ipc_cap_entry_t *cap_entry = find_cap_entry_locked(tbl, cap);
    if (cap_entry == NULL) {
        ipc_lock_release(irq_state);
        return CS_DNE;
    }

    if (cap_entry->kind != IPC_CAP_KIND_ENDPOINT ||
        cap_entry->endpoint_idx >= IPC_MAX_ENDPOINTS) {
        ipc_lock_release(irq_state);
        return CS_DNE;
    }

    ipc_endpoint_t *ep = &endpoints[cap_entry->endpoint_idx];
    if (!ep->live || ep->generation != cap_entry->generation) {
        ipc_lock_release(irq_state);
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
        ipc_lock_release(irq_state);
        return CS_DNE;
    }

    if (oneway) {
        if (!entry->oneway || entry->rep_size != 0) {
            ipc_lock_release(irq_state);
            return CS_INVALIDARG;
        }
        rep = NULL;
        rep_len = 0;
    } else if (entry->oneway) {
        ipc_lock_release(irq_state);
        return CS_INVALIDARG;
    }
    if (entry->req_size != req_len || entry->rep_size != rep_len) {
        ipc_lock_release(irq_state);
        return CS_INVALIDARG;
    }

    if ((req == NULL && req_len > 0) || (rep == NULL && rep_len > 0)) {
        ipc_lock_release(irq_state);
        return CS_INVALIDARG;
    }

    handler = entry->handler;
    ctx = ep->ctx;
    ep_idx = cap_entry->endpoint_idx;

    // Pin the endpoint across the handler invocation. Owner release marks the
    // endpoint dead but cannot drop dispatch/ctx or reuse the slot while
    // inflight is nonzero.
    ep->inflight++;
    frame.endpoint_idx = ep_idx;
    frame.generation = ep->generation;
    frame.prev = tbl->call_stack;
    tbl->call_stack = &frame;

    ipc_lock_release(irq_state);

    cs_error result = handler(ctx, req, req_len, rep, rep_len);

    irq_state = ipc_lock_acquire();
    tbl = get_task_caps_locked(tid);
    if (tbl != NULL) {
        if (tbl->call_stack == &frame) {
            tbl->call_stack = frame.prev;
        } else {
            // Defensive unlink if the frame is not at the top for any reason.
            ipc_call_frame_t **pp = &tbl->call_stack;
            while (*pp != NULL) {
                if (*pp == &frame) {
                    *pp = frame.prev;
                    break;
                }
                pp = &(*pp)->prev;
            }
        }
    }

    ep = &endpoints[ep_idx];
    if (ep->inflight > 0)
        ep->inflight--;
    if (ep->inflight == 0 && !ep->live)
        clear_dead_endpoint_locked(ep);

    ipc_lock_release(irq_state);
    return result;
}

cs_error ipc_call(ipc_cap_t cap, uint32_t op, const void *req, uint32_t req_len, void *rep, uint32_t rep_len)
{
    return ipc_call_internal(cap, op, req, req_len, rep, rep_len, false);
}

cs_error ipc_call_oneway(ipc_cap_t cap, uint32_t op, const void *req, uint32_t req_len)
{
    return ipc_call_internal(cap, op, req, req_len, NULL, 0, true);
}

cs_error ipc_cap_release(ipc_cap_t cap)
{
    if (cap == IPC_CAP_INVALID)
        return CS_DNE;

    cs_id tid = task_current();
    if (!task_id_valid(tid))
        return CS_DNE;

    int irq_state = ipc_lock_acquire();

    ipc_task_caps_t *tbl = get_task_caps_locked(tid);
    ipc_cap_entry_t *cap_entry = find_cap_entry_locked(tbl, cap);
    if (cap_entry == NULL) {
        ipc_lock_release(irq_state);
        return CS_DNE;
    }

    uint32_t kind = cap_entry->kind;
    uint32_t ep_idx = cap_entry->endpoint_idx;
    uint64_t gen = cap_entry->generation;
    bool is_owner = cap_entry->is_owner;

    cap_entry->in_use = false;
    cap_entry->handle = IPC_CAP_INVALID;
    cap_entry->kind = 0;
    cap_entry->endpoint_idx = 0;
    cap_entry->generation = 0;
    cap_entry->is_owner = false;

    if (kind == IPC_CAP_KIND_REGION) {
        if (!is_owner || ep_idx >= IPC_MAX_REGIONS) {
            ipc_lock_release(irq_state);
            return CS_OK;
        }
        ipc_region_t *reg = &regions[ep_idx];
        if (!reg->live || reg->generation != gen) {
            ipc_lock_release(irq_state);
            return CS_OK;
        }
        uintptr_t phys = reg->phys;
        size_t size = reg->size;
        void *kva = reg->kva;
        reg->live = false;
        reg->generation++;
        reg->phys = 0;
        reg->size = 0;
        reg->kva = NULL;
        ipc_lock_release(irq_state);
        if (kva != NULL)
            vmem_unmap(NULL, (intptr_t)kva, size);
        if (kva != NULL)
            vmem_vfree((intptr_t)kva, size);
        physmem_free(phys, size);
        return CS_OK;
    }

    if (kind != IPC_CAP_KIND_ENDPOINT || !is_owner ||
        ep_idx >= IPC_MAX_ENDPOINTS) {
        ipc_lock_release(irq_state);
        return CS_OK;
    }

    ipc_endpoint_t *ep = &endpoints[ep_idx];
    if (!ep->live || ep->generation != gen) {
        ipc_lock_release(irq_state);
        return CS_OK;
    }

    // Mark the endpoint non-live and bump its generation immediately so no new
    // lookup/call can start, while preserving dispatch/ctx for any handler
    // already in flight.
    ep->live = false;
    ep->generation++;
    ep->name[0] = '\0';
    uint64_t dead_gen = ep->generation;

    if (ep->inflight == 0) {
        clear_dead_endpoint_locked(ep);
        ipc_lock_release(irq_state);
        return CS_OK;
    }

    // If the current task is itself running a handler on this endpoint (for
    // example the handler released its own server cap), waiting would deadlock.
    // Defer cleanup to the ipc_call() epilogue when inflight reaches zero.
    bool self_release = false;
    if (tbl != NULL) {
        for (ipc_call_frame_t *f = tbl->call_stack; f != NULL; f = f->prev) {
            if (f->endpoint_idx == ep_idx && f->generation == gen) {
                self_release = true;
                break;
            }
        }
    }
    if (self_release) {
        ipc_lock_release(irq_state);
        return CS_OK;
    }

    // Wait for handlers already in flight to finish before returning, so the
    // server can safely free ctx once ipc_cap_release() returns. The lock is
    // dropped across task_yield().
    for (;;) {
        ipc_lock_release(irq_state);
        task_yield();
        irq_state = ipc_lock_acquire();
        ipc_endpoint_t *cur = &endpoints[ep_idx];
        if (cur->generation != dead_gen) {
            // The dead slot was drained and reused; its cleanup already ran.
            break;
        }
        if (cur->inflight == 0) {
            clear_dead_endpoint_locked(cur);
            break;
        }
    }

    ipc_lock_release(irq_state);
    return CS_OK;
}

cs_error ipc_region_create(uint32_t size, ipc_cap_t *out_cap)
{
    if (out_cap == NULL)
        return CS_INVALIDARG;
    *out_cap = IPC_CAP_INVALID;
    if (size == 0 || size > IPC_MAX_REGION_SIZE)
        return CS_INVALIDARG;

    size_t alloc_size = ((size_t)size + IPC_PAGE_SIZE - 1) &
                        ~(size_t)(IPC_PAGE_SIZE - 1);
    cs_id tid = task_current();
    if (!task_id_valid(tid))
        return CS_DNE;

    ipc_task_caps_t *tbl = ensure_task_caps(tid);
    if (tbl == NULL)
        return CS_OUTOFMEM;

    uintptr_t phys = physmem_alloc(0, 0,
        physmem_alloc_flags_data | physmem_alloc_flags_zero, alloc_size);
    if (phys == PHYSMEM_NO_ALLOC)
        return CS_OUTOFMEM;

    intptr_t kva = vmem_vmalloc(alloc_size);
    if (kva == 0) {
        physmem_free(phys, alloc_size);
        return CS_OUTOFMEM;
    }
    cs_error map_err = vmem_map(NULL, kva, (intptr_t)phys, alloc_size,
        vmem_flags_kernel | vmem_flags_rw | vmem_flags_cachewriteback, 0);
    if (map_err != CS_OK) {
        vmem_vfree(kva, alloc_size);
        physmem_free(phys, alloc_size);
        return map_err;
    }
    memset((void *)kva, 0, alloc_size);

    int irq_state = ipc_lock_acquire();
    uint32_t reg_idx = IPC_MAX_REGIONS;
    for (uint32_t i = 0; i < IPC_MAX_REGIONS; i++) {
        if (!regions[i].live) {
            reg_idx = i;
            break;
        }
    }
    ipc_cap_entry_t *cap_entry = find_free_cap_entry_locked(tbl);
    if (reg_idx == IPC_MAX_REGIONS || cap_entry == NULL) {
        ipc_lock_release(irq_state);
        vmem_unmap(NULL, kva, alloc_size);
        vmem_vfree(kva, alloc_size);
        physmem_free(phys, alloc_size);
        return CS_OUTOFMEM;
    }

    ipc_region_t *reg = &regions[reg_idx];
    reg->generation++;
    reg->live = true;
    reg->phys = phys;
    reg->size = alloc_size;
    reg->kva = (void *)kva;

    ipc_cap_t handle = alloc_handle_locked();
    cap_entry->in_use = true;
    cap_entry->handle = handle;
    cap_entry->kind = IPC_CAP_KIND_REGION;
    cap_entry->endpoint_idx = reg_idx;
    cap_entry->generation = reg->generation;
    cap_entry->is_owner = true;

    *out_cap = handle;
    ipc_lock_release(irq_state);
    return CS_OK;
}

cs_error ipc_region_map(ipc_cap_t cap, void **out_ptr, uint32_t *out_len)
{
    if (out_ptr == NULL)
        return CS_INVALIDARG;
    *out_ptr = NULL;
    if (out_len != NULL)
        *out_len = 0;
    if (cap == IPC_CAP_INVALID)
        return CS_DNE;

    cs_id tid = task_current();
    if (!task_id_valid(tid))
        return CS_DNE;

    int irq_state = ipc_lock_acquire();
    ipc_task_caps_t *tbl = get_task_caps_locked(tid);
    ipc_cap_entry_t *cap_entry = find_cap_entry_locked(tbl, cap);
    if (cap_entry == NULL) {
        ipc_lock_release(irq_state);
        return CS_DNE;
    }
    if (cap_entry->kind != IPC_CAP_KIND_REGION ||
        cap_entry->endpoint_idx >= IPC_MAX_REGIONS) {
        ipc_lock_release(irq_state);
        return CS_TYPEMISMATCH;
    }
    ipc_region_t *reg = &regions[cap_entry->endpoint_idx];
    if (!reg->live || reg->generation != cap_entry->generation) {
        ipc_lock_release(irq_state);
        return CS_DNE;
    }
    *out_ptr = reg->kva;
    if (out_len != NULL)
        *out_len = (uint32_t)reg->size;
    ipc_lock_release(irq_state);
    return CS_OK;
}

bool ipc_region_cap_validate(ipc_cap_t cap, uint32_t max_len)
{
    if (cap == IPC_CAP_INVALID)
        return false;

    cs_id tid = task_current();
    if (!task_id_valid(tid))
        return false;

    int irq_state = ipc_lock_acquire();
    ipc_task_caps_t *tbl = get_task_caps_locked(tid);
    ipc_cap_entry_t *cap_entry = find_cap_entry_locked(tbl, cap);
    if (cap_entry == NULL || cap_entry->kind != IPC_CAP_KIND_REGION ||
        cap_entry->endpoint_idx >= IPC_MAX_REGIONS) {
        ipc_lock_release(irq_state);
        return false;
    }
    ipc_region_t *reg = &regions[cap_entry->endpoint_idx];
    bool ok = reg->live && reg->generation == cap_entry->generation &&
              (size_t)max_len <= reg->size;
    ipc_lock_release(irq_state);
    return ok;
}

bool ipc_cap_is_valid(ipc_cap_t cap)
{
    if (cap == IPC_CAP_INVALID)
        return false;

    cs_id tid = task_current();
    if (!task_id_valid(tid))
        return false;

    int irq_state = ipc_lock_acquire();
    ipc_task_caps_t *tbl = get_task_caps_locked(tid);
    ipc_cap_entry_t *cap_entry = find_cap_entry_locked(tbl, cap);
    if (cap_entry == NULL) {
        ipc_lock_release(irq_state);
        return false;
    }
    bool ok = false;
    if (cap_entry->kind == IPC_CAP_KIND_ENDPOINT &&
        cap_entry->endpoint_idx < IPC_MAX_ENDPOINTS) {
        ipc_endpoint_t *ep = &endpoints[cap_entry->endpoint_idx];
        ok = ep->live && ep->generation == cap_entry->generation;
    } else if (cap_entry->kind == IPC_CAP_KIND_REGION &&
               cap_entry->endpoint_idx < IPC_MAX_REGIONS) {
        ipc_region_t *reg = &regions[cap_entry->endpoint_idx];
        ok = reg->live && reg->generation == cap_entry->generation;
    }
    ipc_lock_release(irq_state);
    return ok;
}

uint32_t ipc_live_endpoint_count(void)
{
    uint32_t count = 0;
    int irq_state = ipc_lock_acquire();
    for (uint32_t i = 0; i < IPC_MAX_ENDPOINTS; i++) {
        if (endpoints[i].live)
            count++;
    }
    ipc_lock_release(irq_state);
    return count;
}

uint32_t ipc_current_task_cap_count(void)
{
    cs_id tid = task_current();
    if (!task_id_valid(tid))
        return 0;

    uint32_t count = 0;
    int irq_state = ipc_lock_acquire();
    ipc_task_caps_t *tbl = get_task_caps_locked(tid);
    if (tbl != NULL) {
        for (uint32_t i = 0; i < IPC_MAX_CAPS_PER_TASK; i++) {
            if (tbl->caps[i].in_use)
                count++;
        }
    }
    ipc_lock_release(irq_state);
    return count;
}

void sysipc_register_tests(void);

int module_init()
{
    memset(endpoints, 0, sizeof(endpoints));
    memset(regions, 0, sizeof(regions));
    for (uint32_t i = 0; i < IPC_MAX_TASKS; i++)
        task_caps[i] = NULL;
    next_handle = 1;
    ipc_lock = 0;

    sysipc_register_tests();
    return 0;
}
