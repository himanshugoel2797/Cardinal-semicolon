// Copyright (c) 2018 Himanshu Goel
//
// This software is released under the MIT License.
// https://opensource.org/licenses/MIT

#ifndef CARDINAL_VIRTIO_COMMON_MAIN_H
#define CARDINAL_VIRTIO_COMMON_MAIN_H

#include <types.h>
#include <stddef.h>
#include <cardinal/local_spinlock.h>

#include "pci/pci.h"
#include "SysTaskMgr/task.h"

typedef struct PACKED
{
    uint8_t capID;
    uint8_t nextPtr;
    uint8_t capLen;
    uint8_t cfg_type;
    uint8_t bar;
    uint8_t padding[3];
    uint32_t offset;
    uint32_t length;
} virtio_pci_cap_t;

typedef enum
{
    virtio_pci_cap_cfg_common = 1,
    virtio_pci_cap_cfg_notify = 2,
    virtio_pci_cap_cfg_isr = 3,
    virtio_pci_cap_cfg_device = 4,
    virtio_pci_cap_cfg_pci = 5,
} virtio_pci_cap_cfg_type_t;

typedef struct
{
    uint32_t device_feature_select; /* read-write */
    uint32_t device_feature;        /* read-only for driver */
    uint32_t driver_feature_select; /* read-write */
    uint32_t driver_feature;        /* read-write */
    uint16_t msix_config;           /* read-write */
    uint16_t num_queues;            /* read-only for driver */

#define ACKNOWLEDGE (1)
#define DRIVER (2)
#define FEATURES_OK (8)
#define DRIVER_OK (4)
    uint8_t device_status;     /* read-write */
    uint8_t config_generation; /* read-only for driver */

    uint16_t queue_select;      /* read-write */
    uint16_t queue_size;        /* read-write, power of 2, or 0. */
    uint16_t queue_msix_vector; /* read-write */
    uint16_t queue_enable;      /* read-write */
    uint16_t queue_notify_off;  /* read-only for driver */
    uint64_t queue_desc;        /* read-write */
    uint64_t queue_avail;       /* read-write */
    uint64_t queue_used;        /* read-write */
} virtio_pci_common_cfg_t;

typedef struct PACKED
{
    virtio_pci_cap_t cap;
    uint32_t notify_multiplier;
} virtio_pci_notif_cfg_t;

/*
 * Split-virtqueue layout offsets within the ring allocation returned by
 * virtio_setupqueue(). The used ring must be 4-byte aligned per the virtio
 * spec (we align to 8 since used elements are two u32s). Keep all drivers using
 * these helpers so the device-visible addresses and driver pointers agree.
 */
static inline size_t virtio_queue_avail_offset(uint16_t qlen)
{
    return 16u * (size_t)qlen;
}

static inline size_t virtio_queue_used_offset(uint16_t qlen)
{
    size_t off = 16u * (size_t)qlen + 6u + 2u * (size_t)qlen;
    return (off + 7u) & ~(size_t)7u;
}

static inline size_t virtio_queue_total_size(uint16_t qlen)
{
    return virtio_queue_used_offset(qlen) + 6u + 8u * (size_t)qlen;
}

/* Arbitrary descriptor layouts. */
#define VIRTIO_F_ANY_LAYOUT (1 << 27)
/* Support for indirect descriptors */
#define VIRTIO_F_INDIRECT_DESC (1 << 28)
/* Support for avail_event and used_event fields */
#define VIRTIO_F_EVENT_IDX (1 << 29)

/* This marks a buffer as continuing via the next field. */
#define VIRTQ_DESC_F_NEXT 1
/* This marks a buffer as device write-only (otherwise device read-only). */
#define VIRTQ_DESC_F_WRITE 2
/* This means the buffer contains a list of buffer descriptors. */
#define VIRTQ_DESC_F_INDIRECT 4

typedef struct
{
    uint64_t addr;  /* Address (guest-physical). */
    uint32_t len;   /* Length. */
    uint16_t flags; /* The flags as indicated above. */
    uint16_t next;  /* Next field if flags & NEXT */
} virtq_desc_t;

typedef struct
{
    uint16_t flags;
    volatile uint16_t idx;
    uint16_t ring[0];
} virtq_avail_t;

typedef struct
{
    uint32_t id;
    uint32_t len;
} virtq_used_elem_t;

typedef struct PACKED
{
    uint16_t flags;
    volatile uint16_t idx;
    virtq_used_elem_t ring[0];
} virtq_used_t;

typedef struct
{
    void *virt;
    intptr_t phys;
    size_t len;
} virtio_phys_virt_addrpair_t;

typedef struct virtio_virtq_cmd_state
{
    virtio_phys_virt_addrpair_t cmd;
    virtio_phys_virt_addrpair_t resp;
    bool waiting;
    bool finished;
    int q;
    int idx;
    uint32_t used_len;  // bytes the device wrote into the buffer (from the used ring)
    void (*handler)(struct virtio_virtq_cmd_state *);
} virtio_virtq_cmd_state_t;

typedef struct
{
    virtio_pci_common_cfg_t *common_cfg;
    volatile uint32_t *isr_cfg;
    virtio_pci_notif_cfg_t *notif_cfg;
    void *dev_cfg;

    int *avail_idx;
    int *used_idx;
    virtio_virtq_cmd_state_t **cmds;

    intptr_t notif_bar;
    pci_config_t *device;

    int cmd_lock;                 /* local_spinlock: queue submission state */
    int irq_vector;
    void (*irq_handler)(int);

    /* Completion callback in progress (allows a handler to repost its own
     * descriptor without another submitter racing it). */
    bool completing;
    int completing_q;
    int completing_slot;
    cs_id completing_task;
} virtio_state_t;

PRIVATE virtio_state_t *virtio_initialize(void *ecam_addr, void (*int_handler)(int), virtio_virtq_cmd_state_t **cmds, int *avail_idx, int *used_idx);

PRIVATE uint32_t virtio_getfeatures(virtio_state_t *state, int idx);

PRIVATE void virtio_setfeatures(virtio_state_t *state, int idx, uint32_t val);

PRIVATE bool virtio_features_ok(virtio_state_t *state);

PRIVATE void virtio_driver_ok(virtio_state_t *state);

PRIVATE void *virtio_setupqueue(virtio_state_t *state, int idx, int entcnt);

PRIVATE void virtio_notify(virtio_state_t *state, int idx);

PRIVATE void virtio_addresponse(virtio_state_t *state, int idx, void *buf, int len, void (*resp_handler)(virtio_virtq_cmd_state_t *));

PRIVATE void virtio_postcmd_noresp(virtio_state_t *state, int idx, void *cmd, int len, void (*resp_handler)(virtio_virtq_cmd_state_t *));

PRIVATE void virtio_postcmd(virtio_state_t *state, int idx, void *cmd, int len, void *resp, int response_len, void (*resp_handler)(virtio_virtq_cmd_state_t *));

PRIVATE void virtio_accept_used(virtio_state_t *state, int idx);

/* Best-effort teardown: reset the device, drop its interrupt handler, and free
 * the transport state. Used by drivers that fail partway through bring-up. */
PRIVATE void virtio_shutdown(virtio_state_t *state);

/* ---------------------------------------------------------------------------
 * Shared ISR + poll-loop scaffolding
 *
 * Each virtio device driver that needs an interrupt-driven polling task should:
 *   1. Declare a static virtio_poll_state_t (one per driver instance).
 *   2. In its ISR (signature void(*)(int)), call virtio_poll_signal().
 *   3. In its kernel task entry, call virtio_run_poll_loop() with a callback
 *      that performs the device-specific work inside the queue lock.
 *
 * This keeps the three duplicated globals and the loop frame in one place
 * while letting each driver module own its own state instance (required because
 * gpu and net are separate .celf modules loaded independently).
 * --------------------------------------------------------------------------- */

typedef struct {
    int signalled;
    int inited;
    int poll_always; /* poll even without an interrupt (missed-MSI fallback) */
    int queue_avl;   /* local_spinlock — 0 = unlocked */
} virtio_poll_state_t;

static inline void virtio_poll_set_inited(virtio_poll_state_t *ps, int v)
{
    __atomic_store_n(&ps->inited, v, __ATOMIC_RELEASE);
}
static inline int virtio_poll_get_inited(virtio_poll_state_t *ps)
{
    return __atomic_load_n(&ps->inited, __ATOMIC_ACQUIRE);
}
static inline void virtio_poll_set_signalled(virtio_poll_state_t *ps, int v)
{
    __atomic_store_n(&ps->signalled, v, __ATOMIC_RELEASE);
}
static inline void virtio_poll_set_poll_always(virtio_poll_state_t *ps, int v)
{
    __atomic_store_n(&ps->poll_always, v, __ATOMIC_RELEASE);
}
static inline int virtio_poll_get_poll_always(virtio_poll_state_t *ps)
{
    return __atomic_load_n(&ps->poll_always, __ATOMIC_ACQUIRE);
}

/* Called from the driver's ISR (void(*)(int)) to mark a pending event. */
static inline void virtio_poll_signal(virtio_poll_state_t *ps)
{
    virtio_poll_set_signalled(ps, 1);
}

/*
 * Task-loop body.  Blocks until ps->inited is set, then spins waiting for
 * ps->signalled, takes ps->queue_avl, clears the signal, invokes poll_cb(ctx)
 * for the device-specific work, then releases the lock.  Never returns.
 *
 * poll_cb must NOT touch ps->signalled or ps->queue_avl directly.
 */
static inline void virtio_run_poll_loop(virtio_poll_state_t *ps,
                                        void (*poll_cb)(void *ctx),
                                        void *ctx)
{
    while (!virtio_poll_get_inited(ps))
        task_yield();

    while (true)
    {
        bool ran = false;
        bool signalled = false;
        if (__atomic_load_n(&ps->signalled, __ATOMIC_ACQUIRE) ||
            virtio_poll_get_poll_always(ps))
        {
            local_spinlock_lock(&ps->queue_avl);
            signalled = __atomic_load_n(&ps->signalled, __ATOMIC_ACQUIRE);
            virtio_poll_set_signalled(ps, 0);
            poll_cb(ctx);
            local_spinlock_unlock(&ps->queue_avl);
            ran = true;
        }
        // Only an actual interrupt counts as work. A poll_always fallback pass
        // with no signal sleeps too, so periodic pollers do not spin at 100%.
        if (ran && signalled)
            task_yield();
        else
            task_sleep(task_current(), MS(1));
    }
}

#endif