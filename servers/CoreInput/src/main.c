/**
 * Copyright (c) 2018 Himanshu Goel
 *
 * This software is released under the MIT License.
 * https://opensource.org/licenses/MIT
 */

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdlib.h>
#include <stdlist.h>
#include <stdqueue.h>
#include <cardinal/local_spinlock.h>
#include <types.h>

#include "SysTaskMgr/task.h"
#include "CoreInput/input.h"
#include "input.h"

static int device_list_lock = 0;
static list_t device_list;

static int event_lock = 0;
static queue_t event_queue;

// The list stores these wrappers so the poll task can drop device_list_lock
// while calling into a device without the descriptor being freed by a
// concurrent unregister.
typedef struct device_entry
{
    input_device_desc_t *desc;
    int refs;
    bool removed;
} device_entry_t;

int input_device_register(input_device_desc_t *desc)
{
    if (desc == NULL)
        return -1;

    if (desc->handlers.has_pending == NULL)
        return -1;

    if (desc->handlers.read == NULL)
        return -1;

    device_entry_t *entry = malloc(sizeof(device_entry_t));
    if (entry == NULL)
        return -2;
    entry->desc = desc;
    entry->refs = 0;
    entry->removed = false;

    local_spinlock_lock(&device_list_lock);
    if (list_append(&device_list, entry) != list_error_none)
    {
        local_spinlock_unlock(&device_list_lock);
        free(entry);
        return -2;
    }

    DEBUG_PRINT("[CoreInput] Registered Device:");
    DEBUG_PRINT(desc->name);
    DEBUG_PRINT("\r\n");

    local_spinlock_unlock(&device_list_lock);
    return 0;
}

int input_device_unregister(input_device_desc_t *desc)
{
    if (desc == NULL)
        return -1;

    int found = 0;
    local_spinlock_lock(&device_list_lock);
    uint64_t len = list_len(&device_list);
    for (uint64_t i = 0; i < len; i++)
    {
        device_entry_t *entry = (device_entry_t *)list_at(&device_list, i);
        if (entry != NULL && entry->desc == desc)
        {
            list_remove(&device_list, i);
            entry->removed = true;
            found = 1;
            if (entry->refs == 0)
                free(entry);
            break;
        }
    }
    local_spinlock_unlock(&device_list_lock);
    return found ? 0 : 1;
}

static void read_devices(void *arg)
{
    (void)arg;
    uint64_t cursor = 0;

    while (1)
    {
        device_entry_t *entry = NULL;
        local_spinlock_lock(&device_list_lock);
        uint64_t len = list_len(&device_list);
        if (len > 0)
        {
            if (cursor >= len)
                cursor = 0;
            entry = (device_entry_t *)list_at(&device_list, cursor);
            if (entry != NULL)
                entry->refs++;
        }
        else
        {
            cursor = 0;
        }
        local_spinlock_unlock(&device_list_lock);

        bool did_work = false;
        if (entry != NULL)
        {
            input_device_desc_t *desc = entry->desc;
            while (desc->handlers.has_pending(desc->state))
            {
                if (queue_full(&event_queue))
                    break; //Queue is full

                input_device_event_t *event = malloc(sizeof(input_device_event_t));
                if (event == NULL)
                    break;
                desc->handlers.read(desc->state, event);
                if (!queue_tryenqueue(&event_queue, (uint64_t)event))
                {
                    free(event);
                    break;
                }
                did_work = true;
            }

            local_spinlock_lock(&device_list_lock);
            entry->refs--;
            bool free_entry = entry->removed && entry->refs == 0;
            local_spinlock_unlock(&device_list_lock);
            if (free_entry)
                free(entry);
            cursor++;
        }
        //TODO: events are enqueued in device-poll order, not timestamp order;
        //cross-device timestamp ordering is not yet implemented.

        if (did_work)
            task_yield();
        else
            task_sleep(task_current(), MS(1));
    }
}

void coreinput_register_tests(void);

int module_init()
{
    local_spinlock_lock(&device_list_lock);
    int list_rc = list_init(&device_list);
    local_spinlock_unlock(&device_list_lock);
    if (list_rc != 0)
        return -1;

    local_spinlock_lock(&event_lock);
    int queue_rc = queue_init(&event_queue, INPUT_EVENT_BUFFER_CNT);
    local_spinlock_unlock(&event_lock);
    if (queue_rc != 0)
    {
        local_spinlock_lock(&device_list_lock);
        list_fini(&device_list);
        local_spinlock_unlock(&device_list_lock);
        return -1;
    }

    cs_id pid = 0;
    task_create_kernel("core_input_updater", task_permissions_kernel, &pid);
    task_start_kernel(pid, read_devices, NULL);

    coreinput_register_tests();

    return 0;
}
