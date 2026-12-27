/**
 * Copyright (c) 2018 Himanshu Goel
 *
 * This software is released under the MIT License.
 * https://opensource.org/licenses/MIT
 */

#include <stdlib.h>
#include <stdqueue.h>
#include <cardinal/local_spinlock.h>

#include "CorePower/power.h"

#define POWER_DEVICE_QUEUE_SIZE 1024

static queue_t devices;
static int devices_lock;
static int devices_ready = 0;

//Register a power management device
int pwr_register(pwr_device_t *device) {
    if (device == NULL)
        return -1;

    int retVal = 0;

    local_spinlock_lock(&devices_lock);
    if (!devices_ready || !queue_tryenqueue(&devices, (uint64_t)device))
        retVal = -1;
    local_spinlock_unlock(&devices_lock);

    return retVal;
}

// Snapshot the registered devices matching pwr_class while holding the lock, so
// callbacks can be invoked after the lock is dropped (they may yield/block or
// re-enter the power event path). Returns the number of entries, or -1 on error;
// caller frees *out.
static int snapshot_devices(device_pwr_class_t pwr_class, pwr_device_t ***out) {
    *out = NULL;

    local_spinlock_lock(&devices_lock);
    if (!devices_ready) {
        local_spinlock_unlock(&devices_lock);
        return -1;
    }
    int cap = queue_size(&devices);
    local_spinlock_unlock(&devices_lock);
    if (cap <= 0)
        return -1;

    pwr_device_t **snap = (pwr_device_t **)malloc((size_t)cap * sizeof(*snap));
    if (snap == NULL)
        return -1;

    int count = 0;
    local_spinlock_lock(&devices_lock);
    if (!devices_ready) {
        local_spinlock_unlock(&devices_lock);
        free(snap);
        return -1;
    }
    int entcnt = queue_entcnt(&devices);
    for (int i = 0; i < entcnt; i++) {
        pwr_device_t *device = NULL;
        if (!queue_trydequeue(&devices, (uint64_t *)&device))
            break;
        if (device != NULL && (device->dev_class & pwr_class))
            snap[count++] = device;
        queue_tryenqueue(&devices, (uint64_t)device);
    }
    local_spinlock_unlock(&devices_lock);

    *out = snap;
    return count;
}

//Send a power state change event
int pwr_sendevent_g(device_pwr_class_t pwr_class, global_pwr_state_t state, int p_state) {
    pwr_device_t **snap = NULL;
    int count = snapshot_devices(pwr_class, &snap);
    if (count < 0)
        return -1;

    for (int i = 0; i < count; i++)
        if (snap[i]->event_g != NULL)
            snap[i]->event_g(state, p_state);

    free(snap);
    return 0;
}
int pwr_sendevent_d(device_pwr_class_t pwr_class, device_pwr_state_t state) {
    pwr_device_t **snap = NULL;
    int count = snapshot_devices(pwr_class, &snap);
    if (count < 0)
        return -1;

    for (int i = 0; i < count; i++)
        if (snap[i]->event_d != NULL)
            snap[i]->event_d(state);

    free(snap);
    return 0;
}

void corepower_register_tests(void);

int module_init() {
    int ret = 0;

    local_spinlock_lock(&devices_lock);
    devices_ready = 0;
    if (queue_init(&devices, POWER_DEVICE_QUEUE_SIZE) != 0)
        ret = -1;
    else
        devices_ready = 1;
    local_spinlock_unlock(&devices_lock);

    if (ret != 0)
        return -1;

    corepower_register_tests();
    return 0;
}
