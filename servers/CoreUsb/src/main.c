/**
 * Copyright (c) 2021 Himanshu Goel
 *
 * This software is released under the MIT License.
 * https://opensource.org/licenses/MIT
 */

#include <stdint.h>
#include <stdlib.h>
#include <stdlist.h>
#include <cardinal/local_spinlock.h>

#include "usb_priv.h"
#include "CoreUsb/usb.h"

static list_t hostcontroller_list;
static int hostcontroller_list_lock = 0;

static list_t hostcontroller_handles_list;
static int hostcontroller_handles_list_lock = 0;

static list_t device_handles_list;
static int device_handles_list_lock = 0;

static int devIDs[usb_device_type_count];

void coreusb_register_tests(void);

PRIVATE int module_init()
{
    if (list_init(&hostcontroller_list) != 0)
        return -1;
    if (list_init(&hostcontroller_handles_list) != 0)
        return -1;
    if (list_init(&device_handles_list) != 0)
        return -1;
    coreusb_register_tests();
    return 0;
}

static void usb_device_thread(usb_dev_def_t *device)
{
    while(true)
    {
        semaphore_wait(&device->sema);

        if(device->state == usb_device_state_disconnecting){
            device->state = usb_device_state_driver_disconnected;
            semaphore_signal(&device->sema);
            break; //exit this thread
        }

        semaphore_signal(&device->sema);
    }
}

int usb_register_hostcontroller(usb_hci_desc_t *desc, void **handle)
{
    if (desc == NULL || handle == NULL)
        return -1;
    *handle = NULL;
    if ((unsigned)desc->device_type >= (unsigned)usb_device_type_count)
        return -1;

    usb_hci_def_t *def = (usb_hci_def_t *)malloc(sizeof(usb_hci_def_t));
    if (def == NULL)
        return -1;

    usb_device_type_t devType;
    local_spinlock_lock(&hostcontroller_list_lock);
    local_spinlock_lock(&desc->lock);
    {
        if (list_append(&hostcontroller_list, desc) != list_error_none)
        {
            local_spinlock_unlock(&desc->lock);
            local_spinlock_unlock(&hostcontroller_list_lock);
            free(def);
            return -1;
        }

        devType = desc->device_type;
        def->type = devType;
        def->device = *desc;
        def->idx = 0;
        DEBUG_PRINT("[CoreUsb] Registered ");
        switch(desc->device_type)
        {
            case usb_device_type_uhci:
                DEBUG_PRINT("UHCI: ");
                break;
            case usb_device_type_ehci:
                DEBUG_PRINT("EHCI: ");
                break;
            case usb_device_type_ohci:
                DEBUG_PRINT("OHCI: ");
                break;
            case usb_device_type_xhci:
                DEBUG_PRINT("xHCI: ");
                break;
            default:
                DEBUG_PRINT("unknown: ");
                break;
        }
        DEBUG_PRINT(desc->name);
        DEBUG_PRINT("\r\n");
    }
    local_spinlock_unlock(&desc->lock);
    local_spinlock_unlock(&hostcontroller_list_lock);
    
    local_spinlock_lock(&hostcontroller_handles_list_lock);
    {
        def->idx = devIDs[devType]++;
        if (list_append(&hostcontroller_handles_list, def) != list_error_none)
        {
            devIDs[devType]--;
            local_spinlock_unlock(&hostcontroller_handles_list_lock);
            local_spinlock_lock(&hostcontroller_list_lock);
            list_remove_value(&hostcontroller_list, desc);
            local_spinlock_unlock(&hostcontroller_list_lock);
            free(def);
            return -1;
        }
        *handle = def;
    }
    local_spinlock_unlock(&hostcontroller_handles_list_lock);

    return 0;
}

int usb_register_device(usb_device_t *desc, void **handle)
{
    if (desc == NULL || handle == NULL)
        return -1;
    *handle = NULL;

    usb_dev_def_t *def = (usb_dev_def_t *)malloc(sizeof(usb_dev_def_t));
    if (def == NULL)
        return -1;

    def->device = *desc;
    // usb_device_t carries no device-class/type, so there is nothing to set
    // def->type from here. It was previously left uninitialised and then used
    // to index devIDs[] -- an out-of-bounds read/write on garbage. Pin it to
    // a valid in-range value until usb_device_t gains a real type/class field
    // (tracked in notes/AUDIT.md).
    def->type = usb_device_type_unknown;
    def->state = usb_device_state_uninitialized;
    def->idx = 0;
    def->dev_list_idx = 0;
    semaphore_init(&def->sema);

    if (task_create_kernel(def->device.name, task_permissions_kernel, &def->thread_id) != CS_OK)
    {
        free(def);
        return -1;
    }

    local_spinlock_lock(&device_handles_list_lock);
    {
        if (list_append(&device_handles_list, def) != list_error_none)
        {
            local_spinlock_unlock(&device_handles_list_lock);
            task_end_kernel(def->thread_id);
            free(def);
            return -1;
        }
        def->idx = devIDs[def->type]++;
        def->dev_list_idx = (uint32_t)(list_len(&device_handles_list) - 1);

        DEBUG_PRINT("[CoreUsb] Registered Device");
    }
    local_spinlock_unlock(&device_handles_list_lock);

    if (task_start_kernel(def->thread_id, usb_device_thread, def) != CS_OK)
    {
        local_spinlock_lock(&device_handles_list_lock);
        list_remove_value(&device_handles_list, def);
        devIDs[def->type]--;
        local_spinlock_unlock(&device_handles_list_lock);
        task_end_kernel(def->thread_id);
        free(def);
        return -1;
    }

    semaphore_signal(&def->sema);
    *handle = def;
    return 0;
}

int usb_remove_device(void *handle)
{
    if (handle == NULL)
        return -1;

    // Claim the handle by removing it from the list before dereferencing it.
    // This avoids stale-index removals after earlier devices were removed and
    // makes a second remove of the same pointer fail cleanly instead of
    // dereferencing/re-freeing it.
    local_spinlock_lock(&device_handles_list_lock);
    int found = list_remove_value(&device_handles_list, handle);
    local_spinlock_unlock(&device_handles_list_lock);
    if (!found)
        return -1;

    usb_dev_def_t *def = (usb_dev_def_t *)handle;
    semaphore_wait(&def->sema);
    def->state = usb_device_state_disconnecting;

    while(def->state != usb_device_state_driver_disconnected){
        semaphore_signal(&def->sema);
        task_yield();
        semaphore_wait(&def->sema);
    }

    //device thread has exited, clean up device entry
    free(def);

    return 0;
}

//TODO: CoreUsb spins up a new task to handle this device if connection or ends the task if disconnection
//TODO: CoreUsb can load up new modules to support different device types
