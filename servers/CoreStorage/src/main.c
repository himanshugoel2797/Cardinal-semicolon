/**
 * Copyright (c) 2018 hgoel
 *
 * This software is released under the MIT License.
 * https://opensource.org/licenses/MIT
 *
 * CoreStorage: registry of block devices (with simple block I/O dispatch) and of
 * filesystem providers. A driver registers a block device; a filesystem (e.g.
 * cardfs) registers a provider and is offered each device via its probe. This is
 * the foundation userspace file I/O will sit on (still TODO -- see
 * notes/servers/CoreStorage/filesystem-direction.md).
 */

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdlist.h>
#include <cardinal/local_spinlock.h>

#include "SysTaskMgr/task.h"
#include "CoreStorage/storage.h"

typedef enum {
    BLOCKDEV_STATE_UNCLAIMED = 0,
    BLOCKDEV_STATE_PROBING,
    BLOCKDEV_STATE_CLAIMED,
    BLOCKDEV_STATE_REMOVING,
} blockdev_state_t;

// Internal block-device record. `desc` is first so the public handle (a
// storage_blockdev_t *) can be converted back to the entry by casting.
typedef struct blockdev_entry {
    storage_blockdev_t desc;
    blockdev_state_t state;
    uint32_t refs;        // in-flight probes + I/O + registration holds
    cs_id probe_owner;    // task currently running probe, if probe_active
    int probe_active;
    int free_on_release;  // unregister deferred because called from its own probe
    uint64_t id;          // monotonic id for safe snapshot iteration
} blockdev_entry_t;

typedef struct fsprovider_entry {
    storage_fsprovider_t desc;
} fsprovider_entry_t;

typedef enum {
    PROBE_SKIPPED = 0,
    PROBE_DECLINED,
    PROBE_CLAIMED,
    PROBE_REMOVED,
} probe_outcome_t;

static list_t blockdev_list;
static int blockdev_lock = 0;
static uint64_t next_blockdev_id = 0;

static list_t fsprovider_list;
static int fsprovider_lock = 0;

static blockdev_entry_t *blockdev_find_locked(void *handle) {
    if (handle == NULL)
        return NULL;
    uint64_t n = list_len(&blockdev_list);
    for (uint64_t i = 0; i < n; i++) {
        blockdev_entry_t *e = (blockdev_entry_t *)list_at(&blockdev_list, i);
        if (e != NULL && (void *)&e->desc == handle)
            return e;
    }
    return NULL;
}

// Drop one reference; if the device was unregistered from within its own probe
// (so unregister could not wait), the last reference frees the entry.
static void blockdev_release(blockdev_entry_t *entry) {
    local_spinlock_lock(&blockdev_lock);
    if (entry->refs > 0)
        entry->refs--;
    int free_now = (entry->state == BLOCKDEV_STATE_REMOVING &&
                    entry->refs == 0 && entry->free_on_release);
    local_spinlock_unlock(&blockdev_lock);
    if (free_now)
        free(entry);
}

// Caller holds blockdev_lock. Atomically transition UNCLAIMED -> PROBING and
// take a reference so the entry stays alive while the callback runs unlocked.
static int blockdev_begin_probe_locked(blockdev_entry_t *entry) {
    if (entry == NULL || entry->state != BLOCKDEV_STATE_UNCLAIMED)
        return 0;
    entry->state = BLOCKDEV_STATE_PROBING;
    entry->probe_active = 1;
    entry->probe_owner = task_current();
    entry->refs++;
    return 1;
}

// Complete a probe whose PROBING transition was done by
// blockdev_begin_probe_locked(). Drops the probe reference and records the
// claim decision atomically. Must not touch `entry` after this returns: it may
// have been freed if unregister was called from inside the probe callback.
static probe_outcome_t blockdev_finish_probe(blockdev_entry_t *entry, int probe_rc) {
    local_spinlock_lock(&blockdev_lock);
    probe_outcome_t out;
    if (entry->state == BLOCKDEV_STATE_PROBING) {
        if (probe_rc == 0) {
            entry->state = BLOCKDEV_STATE_CLAIMED;
            entry->desc.claimed = 1;
            out = PROBE_CLAIMED;
        } else {
            entry->state = BLOCKDEV_STATE_UNCLAIMED;
            entry->desc.claimed = 0;
            out = PROBE_DECLINED;
        }
    } else {
        // Unregister marked the device REMOVING while the probe was running.
        out = (entry->state == BLOCKDEV_STATE_REMOVING) ? PROBE_REMOVED
                                                        : PROBE_DECLINED;
    }
    entry->probe_active = 0;
    entry->probe_owner = 0;
    if (entry->refs > 0)
        entry->refs--;
    int free_now = (entry->state == BLOCKDEV_STATE_REMOVING &&
                    entry->refs == 0 && entry->free_on_release);
    local_spinlock_unlock(&blockdev_lock);
    if (free_now)
        free(entry);
    return out;
}

// Offer one block device to each registered fs provider; first to claim wins.
// Called outside locks so providers can do block I/O while probing. `entry`
// must be kept alive by the caller (registration ref).
static void probe_device_against_providers(blockdev_entry_t *entry) {
    storage_fsprovider_t **providers = NULL;
    uint64_t n = 0;

    local_spinlock_lock(&fsprovider_lock);
    n = list_len(&fsprovider_list);
    local_spinlock_unlock(&fsprovider_lock);

    if (n == 0)
        return;

    providers = (storage_fsprovider_t **)malloc((size_t)n * sizeof(*providers));
    if (providers == NULL)
        return;

    uint64_t copied = 0;
    local_spinlock_lock(&fsprovider_lock);
    uint64_t len = list_len(&fsprovider_list);
    if (len > n)
        len = n;
    for (uint64_t i = 0; i < len; i++) {
        fsprovider_entry_t *pe = (fsprovider_entry_t *)list_at(&fsprovider_list, i);
        providers[i] = (pe != NULL) ? &pe->desc : NULL;
    }
    copied = len;
    local_spinlock_unlock(&fsprovider_lock);

    for (uint64_t i = 0; i < copied; i++) {
        storage_fsprovider_t *p = providers[i];
        if (p == NULL || p->probe == NULL)
            continue;

        local_spinlock_lock(&blockdev_lock);
        int started = blockdev_begin_probe_locked(entry);
        blockdev_state_t st = entry->state;
        local_spinlock_unlock(&blockdev_lock);
        if (!started) {
            if (st == BLOCKDEV_STATE_CLAIMED || st == BLOCKDEV_STATE_REMOVING)
                break;
            continue; // another provider is probing; skip it here
        }

        int rc = p->probe(&entry->desc);
        probe_outcome_t out = blockdev_finish_probe(entry, rc);
        if (out == PROBE_CLAIMED || out == PROBE_REMOVED)
            break;
    }
    free(providers);
}

int storage_register_blockdev(storage_blockdev_t *desc, void **handle) {
    if (handle != NULL)
        *handle = NULL;
    if (desc == NULL)
        return -1;

    blockdev_entry_t *entry = (blockdev_entry_t *)malloc(sizeof(blockdev_entry_t));
    if (entry == NULL)
        return -2;
    memset(entry, 0, sizeof(*entry));
    entry->desc = *desc;
    entry->desc.claimed = 0;  // CoreStorage-internal; ignore caller's value
    entry->state = BLOCKDEV_STATE_UNCLAIMED;
    entry->refs = 1;  // registration ref held across initial probe pass
    entry->free_on_release = 0;

    local_spinlock_lock(&blockdev_lock);
    entry->id = ++next_blockdev_id;
    list_error_t err = list_append(&blockdev_list, entry);
    local_spinlock_unlock(&blockdev_lock);
    if (err != list_error_none) {
        free(entry);
        return -2;
    }

    if (handle != NULL)
        *handle = &entry->desc;

    DEBUG_PRINT("[CoreStorage] Registered block device: ");
    DEBUG_PRINT(entry->desc.name);
    DEBUG_PRINT("\r\n");

    // Let any already-registered filesystem provider mount it.
    probe_device_against_providers(entry);
    blockdev_release(entry);
    return 0;
}

int storage_register_fsprovider(storage_fsprovider_t *desc) {
    if (desc == NULL)
        return -1;

    fsprovider_entry_t *p = (fsprovider_entry_t *)malloc(sizeof(fsprovider_entry_t));
    if (p == NULL)
        return -2;
    memset(p, 0, sizeof(*p));
    p->desc = *desc;

    local_spinlock_lock(&fsprovider_lock);
    list_error_t err = list_append(&fsprovider_list, p);
    local_spinlock_unlock(&fsprovider_lock);
    if (err != list_error_none) {
        free(p);
        return -2;
    }

    DEBUG_PRINT("[CoreStorage] Registered fs provider: ");
    DEBUG_PRINT(p->desc.name);
    DEBUG_PRINT("\r\n");

    if (p->desc.probe == NULL)
        return 0;

    // Snapshot block-device ids under lock so concurrent unregister cannot shift
    // the list out from under us. Each candidate is re-looked-up and atomically
    // transitioned to PROBING before its callback runs.
    uint64_t *ids = NULL;
    uint64_t n = 0;
    local_spinlock_lock(&blockdev_lock);
    n = list_len(&blockdev_list);
    local_spinlock_unlock(&blockdev_lock);

    if (n > 0)
        ids = (uint64_t *)malloc((size_t)n * sizeof(uint64_t));

    if (ids != NULL) {
        uint64_t copied = 0;
        local_spinlock_lock(&blockdev_lock);
        uint64_t len = list_len(&blockdev_list);
        if (len > n)
            len = n;
        for (uint64_t i = 0; i < len; i++) {
            blockdev_entry_t *e =
                (blockdev_entry_t *)list_at(&blockdev_list, i);
            ids[i] = (e != NULL) ? e->id : 0;
        }
        copied = len;
        local_spinlock_unlock(&blockdev_lock);

        // A provider may legitimately claim several devices, so do not stop at
        // the first match -- but a device claimed here (or earlier) is never
        // offered again, mirroring "first to claim wins".
        for (uint64_t i = 0; i < copied; i++) {
            if (ids[i] == 0)
                continue;
            blockdev_entry_t *cand = NULL;
            local_spinlock_lock(&blockdev_lock);
            uint64_t len = list_len(&blockdev_list);
            for (uint64_t j = 0; j < len; j++) {
                blockdev_entry_t *e =
                    (blockdev_entry_t *)list_at(&blockdev_list, j);
                if (e != NULL && e->id == ids[i]) {
                    if (blockdev_begin_probe_locked(e))
                        cand = e;
                    break;
                }
            }
            local_spinlock_unlock(&blockdev_lock);
            if (cand == NULL)
                continue;
            int rc = p->desc.probe(&cand->desc);
            (void)blockdev_finish_probe(cand, rc);
        }
        free(ids);
    }
    return 0;
}

int storage_unregister_blockdev(void *handle) {
    if (handle == NULL)
        return -1;

    local_spinlock_lock(&blockdev_lock);
    blockdev_entry_t *entry = blockdev_find_locked(handle);
    if (entry == NULL) {
        local_spinlock_unlock(&blockdev_lock);
        return -1;
    }
    (void)list_remove_value(&blockdev_list, entry);
    entry->state = BLOCKDEV_STATE_REMOVING;

    // If unregister is called from this device's own probe callback, waiting
    // for refs to drain would deadlock on the probe ref held by this task.
    // Defer the free to blockdev_finish_probe()/blockdev_release() instead.
    int self_probe = (entry->probe_active && entry->probe_owner == task_current());
    if (self_probe)
        entry->free_on_release = 1;
    local_spinlock_unlock(&blockdev_lock);

    DEBUG_PRINT("[CoreStorage] Unregistered block device: ");
    DEBUG_PRINT(entry->desc.name);
    DEBUG_PRINT("\r\n");

    if (self_probe)
        return 0;

    // No new I/O or probes can start (removed from list, state REMOVING). Wait
    // for existing references to drain before freeing the descriptor.
    for (;;) {
        local_spinlock_lock(&blockdev_lock);
        uint32_t refs = entry->refs;
        local_spinlock_unlock(&blockdev_lock);
        if (refs == 0)
            break;
        task_yield();
    }

    free(entry);
    return 0;
}

int storage_blockdev_count(void) {
    local_spinlock_lock(&blockdev_lock);
    int n = (int)list_len(&blockdev_list);
    local_spinlock_unlock(&blockdev_lock);
    return n;
}

void *storage_blockdev_get(int idx) {
    if (idx < 0)
        return NULL;
    local_spinlock_lock(&blockdev_lock);
    void *r = NULL;
    if ((uint64_t)idx < list_len(&blockdev_list)) {
        blockdev_entry_t *e =
            (blockdev_entry_t *)list_at(&blockdev_list, (uint64_t)idx);
        if (e != NULL)
            r = &e->desc;
    }
    local_spinlock_unlock(&blockdev_lock);
    return r;
}

const storage_blockdev_t *storage_blockdev_info(void *handle) {
    if (handle == NULL)
        return NULL;
    local_spinlock_lock(&blockdev_lock);
    blockdev_entry_t *e = blockdev_find_locked(handle);
    const storage_blockdev_t *r =
        (e != NULL && e->state != BLOCKDEV_STATE_REMOVING) ? &e->desc : NULL;
    local_spinlock_unlock(&blockdev_lock);
    return r;
}

// Validate `handle` is still registered and take an in-flight reference so
// unregister cannot free the entry while the callback runs.
static int blockdev_acquire(void *handle, blockdev_entry_t **out) {
    if (handle == NULL || out == NULL)
        return -1;
    local_spinlock_lock(&blockdev_lock);
    blockdev_entry_t *e = blockdev_find_locked(handle);
    if (e == NULL || e->state == BLOCKDEV_STATE_REMOVING) {
        local_spinlock_unlock(&blockdev_lock);
        return -1;
    }
    e->refs++;
    local_spinlock_unlock(&blockdev_lock);
    *out = e;
    return 0;
}

int storage_blockdev_read(void *handle, uint64_t lba, uint32_t count, void *buf) {
    blockdev_entry_t *entry = NULL;
    if (blockdev_acquire(handle, &entry) != 0)
        return -1;
    int rc = -1;
    if (entry->desc.read != NULL &&
        !(lba > entry->desc.block_count || count > entry->desc.block_count - lba))
        rc = entry->desc.read(entry->desc.state, lba, count, buf);
    blockdev_release(entry);
    return rc;
}

int storage_blockdev_write(void *handle, uint64_t lba, uint32_t count, const void *buf) {
    blockdev_entry_t *entry = NULL;
    if (blockdev_acquire(handle, &entry) != 0)
        return -1;
    int rc = -1;
    if (entry->desc.write != NULL &&
        !(lba > entry->desc.block_count || count > entry->desc.block_count - lba))
        rc = entry->desc.write(entry->desc.state, lba, count, buf);
    blockdev_release(entry);
    return rc;
}

void corestorage_register_tests(void);

int module_init() {
    if (list_init(&blockdev_list) != 0 || list_init(&fsprovider_list) != 0)
        return -1;
    next_blockdev_id = 0;
    DEBUG_PRINT("[CoreStorage] block device + fs-provider registry up\r\n");
    corestorage_register_tests();
    return 0;
}
