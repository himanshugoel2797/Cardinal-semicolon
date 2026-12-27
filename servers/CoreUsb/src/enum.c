/**
 * Copyright (c) 2026 Himanshu Goel
 *
 * This software is released under the MIT License.
 * https://opensource.org/licenses/MIT
 *
 * USB enumeration + class-driver dispatch. Controller-agnostic: it drives a
 * device through address assignment and descriptor reads using the host
 * controller's synchronous transfer handlers, then hands the device to a class
 * driver that registered for its interface class.
 *
 * This is a first cut meant to be reviewed/redesigned (see
 * notes/drivers/uhci-enumeration.md and notes/servers/CoreUsb-roadmap.md).
 */

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <types.h>
#include <cardinal/local_spinlock.h>

#include "CoreUsb/usb.h"
#include "usb_priv.h"
#include "SysTimer/timer.h"

typedef enum {
    usb_enum_slot_free = 0,
    usb_enum_slot_enumerating,
    usb_enum_slot_claimed,
    usb_enum_slot_disconnecting,
} usb_enum_slot_state_t;

struct usb_enum_device {
    usb_hci_desc_t *hc;
    void *hc_handle;  // the host-controller handle (for downstream hub enumeration)
    int address;
    // Topology, used to correlate a disconnect event back to this device:
    //   parent_addr == 0 -> on a root port; else the address of the parent hub.
    int parent_addr;
    int port;
    usb_speed_t speed;
    int max_packet0;
    usb_enum_slot_state_t slot_state;  // guarded by enum_lock
    bool disconnect_pending;           // disconnect requested while enumerating
    uint8_t probe_class;  // class byte dispatched to (for the matching remove cb)
    usb_device_descriptor_t dev_desc;
    uint8_t config_buf[512];
    int config_len;
};

#define MAX_ENUM_DEVICES 32
static struct usb_enum_device enum_devices[MAX_ENUM_DEVICES];
static int enum_lock = 0;

// USB bus addresses 1..127 (0 is the default address). Allocated per device and
// returned to the pool when enumeration fails, when no driver claims a device,
// and on hot-unplug (usb_port_disconnected -> free_enum_device): full recycling.
// alloc_address hands out the lowest free address, so a freed one is reused.
// enum_lock guards both this bitmap and enum_devices.
static uint8_t addr_used[128 / 8];

static inline void addr_bitmap_clear(int addr) {
    addr_used[addr >> 3] &= (uint8_t)~(1 << (addr & 7));
}

static int alloc_address(void) {
    local_spinlock_lock(&enum_lock);
    int addr = -1;
    for (int a = 1; a <= 127; a++)
        if (!(addr_used[a >> 3] & (1 << (a & 7)))) {
            addr_used[a >> 3] |= (uint8_t)(1 << (a & 7));
            addr = a;
            break;
        }
    local_spinlock_unlock(&enum_lock);
    return addr;
}

static void free_address(int addr) {
    if (addr < 1 || addr > 127)
        return;
    local_spinlock_lock(&enum_lock);
    addr_bitmap_clear(addr);
    local_spinlock_unlock(&enum_lock);
}

static usb_class_probe_t class_probes[256] = {0};
static usb_class_remove_t class_removes[256] = {0};

static int enum_on_port(void *hc_handle, int parent_addr, int port, usb_speed_t speed);

int usb_register_class_driver(uint8_t dev_class, usb_class_probe_t probe,
                              usb_class_remove_t remove) {
    class_probes[dev_class] = probe;
    class_removes[dev_class] = remove;
    DEBUG_PRINT("[CoreUsb] Registered class driver\r\n");
    return 0;
}

// Test-only accessors into the otherwise-private class-probe table. See usb.h.
usb_class_probe_t usb_class_driver_probe(uint8_t dev_class) {
    return class_probes[dev_class];
}
usb_class_remove_t usb_class_driver_remove(uint8_t dev_class) {
    return class_removes[dev_class];
}

// A slot is usable by transfer helpers while CoreUsb is still enumerating it
// (including while a class probe runs) or after a driver has claimed it. FREE
// and DISCONNECTING slots reject transfers.
static bool enum_dev_is_active(usb_enum_device_t *dev) {
    if (dev == NULL)
        return false;
    bool active = false;
    local_spinlock_lock(&enum_lock);
    for (int i = 0; i < MAX_ENUM_DEVICES; i++)
        if (&enum_devices[i] == dev) {
            active = (enum_devices[i].slot_state == usb_enum_slot_enumerating ||
                      enum_devices[i].slot_state == usb_enum_slot_claimed);
            break;
        }
    local_spinlock_unlock(&enum_lock);
    return active;
}

static bool enum_dev_disconnect_pending(usb_enum_device_t *dev) {
    bool pending = false;
    local_spinlock_lock(&enum_lock);
    for (int i = 0; i < MAX_ENUM_DEVICES; i++)
        if (&enum_devices[i] == dev) {
            pending = enum_devices[i].disconnect_pending;
            break;
        }
    local_spinlock_unlock(&enum_lock);
    return pending;
}

// Snapshot the fields needed to start a transfer while holding enum_lock.
static bool enum_dev_snapshot(usb_enum_device_t *dev, usb_hci_desc_t **hc_out,
                              int *address_out, usb_speed_t *speed_out,
                              int *mps0_out) {
    if (dev == NULL)
        return false;
    bool ok = false;
    local_spinlock_lock(&enum_lock);
    for (int i = 0; i < MAX_ENUM_DEVICES; i++)
        if (&enum_devices[i] == dev) {
            if ((dev->slot_state == usb_enum_slot_enumerating ||
                 dev->slot_state == usb_enum_slot_claimed) &&
                dev->hc != NULL) {
                *hc_out = dev->hc;
                *address_out = dev->address;
                *speed_out = dev->speed;
                *mps0_out = dev->max_packet0;
                ok = true;
            }
            break;
        }
    local_spinlock_unlock(&enum_lock);
    return ok;
}

// ---- transfer helpers exposed to class drivers ----
int usb_dev_control(usb_enum_device_t *dev, const usb_setup_packet_t *setup,
                    void *data, int data_len) {
    if (setup == NULL)
        return -1;
    usb_hci_desc_t *hc = NULL;
    int address = 0, mps0 = 0;
    usb_speed_t speed = usb_speed_full;
    if (!enum_dev_snapshot(dev, &hc, &address, &speed, &mps0))
        return -1;
    if (hc->handlers.control == NULL)
        return -1;
    return hc->handlers.control(hc->state, address, speed, mps0, setup, data, data_len);
}

int usb_dev_interrupt_in(usb_enum_device_t *dev, int endpoint, int max_packet,
                         void *data, int len) {
    usb_hci_desc_t *hc = NULL;
    int address = 0, mps0 = 0;
    usb_speed_t speed = usb_speed_full;
    if (!enum_dev_snapshot(dev, &hc, &address, &speed, &mps0))
        return -1;
    (void)mps0;
    if (hc->handlers.interrupt_in == NULL)
        return -1;
    // Toggle state is owned by the caller of the lower layer; for simple polled
    // HID we restart at toggle 0 each call -- adequate for boot-protocol reads
    // where we just want the latest report. (A real driver tracks the toggle.)
    return hc->handlers.interrupt_in(hc->state, address, speed, endpoint,
                                     max_packet, 0, data, len);
}

int usb_dev_bulk(usb_enum_device_t *dev, int endpoint, int max_packet,
                 void *data, int len, int dir_in) {
    usb_hci_desc_t *hc = NULL;
    int address = 0, mps0 = 0;
    usb_speed_t speed = usb_speed_full;
    if (!enum_dev_snapshot(dev, &hc, &address, &speed, &mps0))
        return -1;
    (void)mps0;
    if (hc->handlers.bulk == NULL)
        return -1;
    return hc->handlers.bulk(hc->state, address, endpoint, max_packet, 0,
                             data, len, dir_in);
}

const usb_device_descriptor_t *usb_dev_descriptor(usb_enum_device_t *dev) {
    if (!enum_dev_is_active(dev))
        return NULL;
    return &dev->dev_desc;
}
int usb_dev_address(usb_enum_device_t *dev) {
    if (!enum_dev_is_active(dev))
        return -1;
    return dev->address;
}
usb_speed_t usb_dev_speed(usb_enum_device_t *dev) {
    if (!enum_dev_is_active(dev))
        return usb_speed_full;
    return dev->speed;
}

// Locate the first interface's active (alternate setting 0) descriptor offset.
// All descriptor walks validate bLength and stay inside config_len.
static int first_active_interface_offset(usb_enum_device_t *dev) {
    if (dev == NULL || dev->config_len < 0 ||
        dev->config_len > (int)sizeof(dev->config_buf))
        return -1;
    int first_if = -1;
    int off = 0;
    while (off + 2 <= dev->config_len) {
        uint8_t len = dev->config_buf[off];
        uint8_t dtype = dev->config_buf[off + 1];
        if (len < 2 || off + (int)len > dev->config_len)
            break;
        if (dtype == USB_DESC_INTERFACE) {
            if (len < (uint8_t)sizeof(usb_interface_descriptor_t))
                break;
            usb_interface_descriptor_t *iface =
                (usb_interface_descriptor_t *)&dev->config_buf[off];
            if (first_if < 0)
                first_if = off;
            if (iface->bAlternateSetting == 0)
                return off;
        }
        off += len;
    }
    return first_if;
}

static usb_interface_descriptor_t *first_interface(usb_enum_device_t *dev) {
    int off = first_active_interface_offset(dev);
    if (off < 0)
        return NULL;
    return (usb_interface_descriptor_t *)&dev->config_buf[off];
}

int usb_dev_find_endpoint(usb_enum_device_t *dev, int type, int dir_in, int *max_packet) {
    if (!enum_dev_is_active(dev))
        return -1;
    int off = first_active_interface_offset(dev);
    if (off < 0)
        return -1;
    off += dev->config_buf[off];  // skip the interface descriptor itself
    while (off + 2 <= dev->config_len) {
        uint8_t len = dev->config_buf[off];
        uint8_t dtype = dev->config_buf[off + 1];
        if (len < 2 || off + (int)len > dev->config_len)
            break;
        // Endpoints belong to the preceding interface/alt-setting descriptor;
        // stop at the next interface boundary.
        if (dtype == USB_DESC_INTERFACE)
            break;
        if (dtype == USB_DESC_ENDPOINT &&
            len >= (uint8_t)sizeof(usb_endpoint_descriptor_t)) {
            usb_endpoint_descriptor_t *ep =
                (usb_endpoint_descriptor_t *)&dev->config_buf[off];
            if ((ep->bmAttributes & 0x3) == type &&
                (!!(ep->bEndpointAddress & 0x80)) == (!!dir_in)) {
                if (max_packet != NULL)
                    *max_packet = ep->wMaxPacketSize & 0x7FF;
                return ep->bEndpointAddress;
            }
        }
        off += len;
    }
    return -1;
}

int usb_dev_interface_protocol(usb_enum_device_t *dev) {
    if (!enum_dev_is_active(dev))
        return -1;
    usb_interface_descriptor_t *i = first_interface(dev);
    return i ? i->bInterfaceProtocol : -1;
}

int usb_dev_interface_number(usb_enum_device_t *dev) {
    if (!enum_dev_is_active(dev))
        return -1;
    usb_interface_descriptor_t *i = first_interface(dev);
    return i ? i->bInterfaceNumber : -1;
}

// Declare a device a hub (lets controllers that care route to devices behind it).
int usb_dev_mark_hub(usb_enum_device_t *hub, int nports) {
    if (!enum_dev_is_active(hub) || hub->hc == NULL)
        return -1;
    if (hub->hc->handlers.mark_hub != NULL)
        return hub->hc->handlers.mark_hub(hub->hc->state, hub->address, nports);
    return 0;
}

static bool port_has_active_device(void *hc_handle, int parent_addr, int port) {
    bool active = false;
    local_spinlock_lock(&enum_lock);
    for (int i = 0; i < MAX_ENUM_DEVICES; i++) {
        usb_enum_device_t *d = &enum_devices[i];
        if (d->slot_state != usb_enum_slot_free &&
            d->hc_handle == hc_handle &&
            d->parent_addr == parent_addr &&
            d->port == port) {
            active = true;
            break;
        }
    }
    local_spinlock_unlock(&enum_lock);
    return active;
}

// Enumerate a device on a (reset, enabled) downstream port of a hub. The
// downstream device is on the same host controller as the hub (transfers route
// by address). Controllers that need per-device slot setup behind a hub (xHCI)
// prepare it here from the hub topology; then normal enumeration runs.
int usb_dev_enumerate_downstream(usb_enum_device_t *hub, int port, usb_speed_t speed) {
    if (hub == NULL || hub->hc == NULL || hub->hc_handle == NULL ||
        !enum_dev_is_active(hub))
        return -1;
    if (port_has_active_device(hub->hc_handle, hub->address, port)) {
        DEBUG_PRINT("[CoreUsb] downstream port already enumerated\r\n");
        return 0;
    }
    if (hub->hc->handlers.prepare_downstream != NULL) {
        if (hub->hc->handlers.prepare_downstream(hub->hc->state, hub->address, port, speed) != 0) {
            DEBUG_PRINT("[CoreUsb] downstream slot prepare failed\r\n");
            return -1;
        }
    }
    // Record the hub as the parent so a later downstream disconnect resolves to
    // exactly this device (root port N and hub-downstream port N are distinct).
    // enum_on_port cleans up the prepared controller slot on any failure.
    return enum_on_port(hub->hc_handle, hub->address, port, speed);
}

static usb_enum_device_t *alloc_enum_device(usb_hci_desc_t *hc, void *hc_handle,
                                           int address, int parent_addr, int port,
                                           usb_speed_t speed, int max_packet0) {
    local_spinlock_lock(&enum_lock);
    usb_enum_device_t *r = NULL;
    for (int i = 0; i < MAX_ENUM_DEVICES; i++)
        if (enum_devices[i].slot_state == usb_enum_slot_free) {
            usb_enum_device_t *d = &enum_devices[i];
            d->hc = hc;
            d->hc_handle = hc_handle;
            d->address = address;
            d->parent_addr = parent_addr;
            d->port = port;
            d->speed = speed;
            d->max_packet0 = max_packet0;
            d->disconnect_pending = false;
            d->probe_class = 0;
            d->config_len = 0;
            d->slot_state = usb_enum_slot_enumerating;
            r = d;
            break;
        }
    local_spinlock_unlock(&enum_lock);
    return r;
}

// Release an enum slot and the device's bus address back to their pools.
static void free_enum_device(usb_enum_device_t *dev) {
    if (dev == NULL)
        return;
    local_spinlock_lock(&enum_lock);
    int addr = dev->address;
    if (addr >= 1 && addr <= 127)
        addr_bitmap_clear(addr);
    dev->hc = NULL;
    dev->hc_handle = NULL;
    dev->address = 0;
    dev->parent_addr = -1;
    dev->port = -1;
    dev->disconnect_pending = false;
    dev->probe_class = 0;
    dev->slot_state = usb_enum_slot_free;
    local_spinlock_unlock(&enum_lock);
}

static void print_hex16(const char *label, uint16_t v) {
    char tmp[8];
    DEBUG_PRINT(label);
    DEBUG_PRINT(itoa(v, tmp, 16));
    DEBUG_PRINT(" ");
}

// Try a class probe once per class byte. Returns 0 if the driver claimed it.
static int try_probe_class(usb_enum_device_t *dev, uint8_t cls, uint8_t *tried) {
    if (cls == 0)
        return -1;
    uint8_t mask = (uint8_t)(1u << (cls & 7));
    if (tried[cls >> 3] & mask)
        return -1;
    tried[cls >> 3] |= mask;
    if (class_probes[cls] == NULL)
        return -1;
    return class_probes[cls](dev);
}

// Dispatch to the device-level class first (if non-zero), then each active
// interface's class. Returns the claiming class byte, or -1 if none claimed.
static int probe_device_classes(usb_enum_device_t *dev) {
    uint8_t tried[32];
    memset(tried, 0, sizeof(tried));

    uint8_t dev_cls = dev->dev_desc.bDeviceClass;
    if (dev_cls != 0 && try_probe_class(dev, dev_cls, tried) == 0)
        return dev_cls;

    int off = 0;
    while (off + 2 <= dev->config_len) {
        uint8_t len = dev->config_buf[off];
        uint8_t dtype = dev->config_buf[off + 1];
        if (len < 2 || off + (int)len > dev->config_len)
            break;
        if (dtype == USB_DESC_INTERFACE) {
            if (len < (uint8_t)sizeof(usb_interface_descriptor_t))
                break;
            usb_interface_descriptor_t *iface =
                (usb_interface_descriptor_t *)&dev->config_buf[off];
            if (iface->bAlternateSetting == 0 && iface->bInterfaceClass != 0) {
                if (try_probe_class(dev, iface->bInterfaceClass, tried) == 0)
                    return iface->bInterfaceClass;
            }
        }
        off += len;
    }
    return -1;
}

// Core enumeration. `parent_addr` is 0 for a device on a root port, or the
// address of the parent hub for a downstream device -- stored so a later
// disconnect on (hc_handle, parent_addr, port) finds exactly this device.
static int enum_on_port(void *hc_handle, int parent_addr, int port, usb_speed_t speed) {
    if (hc_handle == NULL)
        return -1;
    usb_hci_def_t *def = (usb_hci_def_t *)hc_handle;
    usb_hci_desc_t *hc = &def->device;

    int addr = -1;
    bool addr_assigned = false;
    usb_enum_device_t *dev = NULL;

    if (hc->handlers.control == NULL) {
        DEBUG_PRINT("[CoreUsb] HC has no control handler; cannot enumerate\r\n");
        if (hc->handlers.disconnect != NULL)
            hc->handlers.disconnect(hc->state, 0);
        return -1;
    }

    // 1) Read the first 8 bytes of the device descriptor at the default address
    //    (max packet size for ep0 is unknown -> the spec-guaranteed minimum, 8).
    usb_setup_packet_t s = {USB_REQ_DIR_IN, USB_REQ_GET_DESCRIPTOR,
                            (uint16_t)(USB_DESC_DEVICE << 8), 0, 8};
    uint8_t buf8[8];
    int r = hc->handlers.control(hc->state, 0, speed, 8, &s, buf8, 8);
    if (r < 8) {
        DEBUG_PRINT("[CoreUsb] enum: initial GET_DESCRIPTOR failed\r\n");
        goto fail;
    }
    int mps0 = buf8[7];
    if (mps0 == 0)
        mps0 = 8;

    // 2) Assign an address (1..127; 0 is the default address).
    addr = alloc_address();
    if (addr < 0) {
        DEBUG_PRINT("[CoreUsb] enum: out of USB bus addresses\r\n");
        goto fail;
    }
    usb_setup_packet_t sa = {USB_REQ_DIR_OUT, USB_REQ_SET_ADDRESS, (uint16_t)addr, 0, 0};
    r = hc->handlers.control(hc->state, 0, speed, mps0, &sa, NULL, 0);
    if (r < 0) {
        DEBUG_PRINT("[CoreUsb] enum: SET_ADDRESS failed\r\n");
        goto fail;
    }
    addr_assigned = true;
    // Real wall-clock delay via the calibrated counter (SysTimer), like AHCI/RTL.
    // An iteration-count spin burns a fixed amount of CPU *work*, so on a CPU-shared
    // task it stretches to many seconds; timer_busywait is TSC-paced and returns
    // after the intended real time regardless of scheduling.
    // SET_ADDRESS recovery: spec requires >=2ms; xHCI Address Device command wants more.
    timer_busywait_ns(MS(50));

    dev = alloc_enum_device(hc, hc_handle, addr, parent_addr, port, speed, mps0);
    if (dev == NULL) {
        DEBUG_PRINT("[CoreUsb] enum: no free device slots\r\n");
        goto fail;
    }

    // 3) Full device descriptor at the new address.
    usb_setup_packet_t sd = {USB_REQ_DIR_IN, USB_REQ_GET_DESCRIPTOR,
                             (uint16_t)(USB_DESC_DEVICE << 8), 0, sizeof(usb_device_descriptor_t)};
    r = usb_dev_control(dev, &sd, &dev->dev_desc, sizeof(usb_device_descriptor_t));
    if (r < (int)sizeof(usb_device_descriptor_t)) {
        DEBUG_PRINT("[CoreUsb] enum: device descriptor read failed\r\n");
        goto fail;
    }

    DEBUG_PRINT("[CoreUsb] Enumerated device: ");
    print_hex16("VID=", dev->dev_desc.idVendor);
    print_hex16("PID=", dev->dev_desc.idProduct);
    print_hex16("class=", dev->dev_desc.bDeviceClass);
    DEBUG_PRINT("\r\n");

    // 4) Configuration descriptor: 9 bytes to learn wTotalLength, then the whole.
    usb_config_descriptor_t cfg;
    usb_setup_packet_t sc = {USB_REQ_DIR_IN, USB_REQ_GET_DESCRIPTOR,
                             (uint16_t)(USB_DESC_CONFIG << 8), 0, sizeof(usb_config_descriptor_t)};
    r = usb_dev_control(dev, &sc, &cfg, sizeof(usb_config_descriptor_t));
    if (r < (int)sizeof(usb_config_descriptor_t)) {
        DEBUG_PRINT("[CoreUsb] enum: config descriptor (short) read failed\r\n");
        goto fail;
    }
    int total = cfg.wTotalLength;
    if (total < (int)sizeof(usb_config_descriptor_t)) {
        DEBUG_PRINT("[CoreUsb] enum: invalid config descriptor length\r\n");
        goto fail;
    }
    if (total > (int)sizeof(dev->config_buf))
        total = sizeof(dev->config_buf);
    sc.wLength = (uint16_t)total;
    r = usb_dev_control(dev, &sc, dev->config_buf, total);
    if (r < total) {
        DEBUG_PRINT("[CoreUsb] enum: config descriptor (full) read failed\r\n");
        goto fail;
    }
    dev->config_len = total;

    // 5) Select the configuration.
    usb_setup_packet_t scfg = {USB_REQ_DIR_OUT, USB_REQ_SET_CONFIGURATION,
                               cfg.bConfigurationValue, 0, 0};
    r = usb_dev_control(dev, &scfg, NULL, 0);
    if (r < 0) {
        DEBUG_PRINT("[CoreUsb] enum: SET_CONFIGURATION failed\r\n");
        goto fail;
    }

    // A disconnect that raced with enumeration is deferred: abort before
    // handing the device to a class driver.
    if (enum_dev_disconnect_pending(dev)) {
        DEBUG_PRINT("[CoreUsb] enum: disconnected during enumeration\r\n");
        goto fail;
    }

    // 6) Dispatch to the device-level class and/or an interface class driver.
    int claimed_class = probe_device_classes(dev);
    if (claimed_class >= 0) {
        bool claimed = false;
        bool immediate_remove = false;

        local_spinlock_lock(&enum_lock);
        if (dev->slot_state == usb_enum_slot_enumerating) {
            dev->probe_class = (uint8_t)claimed_class;
            if (dev->disconnect_pending) {
                dev->slot_state = usb_enum_slot_disconnecting;
                immediate_remove = true;
            } else {
                dev->slot_state = usb_enum_slot_claimed;
                claimed = true;
            }
        }
        local_spinlock_unlock(&enum_lock);

        if (claimed) {
            DEBUG_PRINT("[CoreUsb] dispatched to class driver\r\n");
            return 0;
        }
        if (immediate_remove) {
            // Probe succeeded but a disconnect arrived while it was running.
            if (class_removes[dev->probe_class] != NULL)
                class_removes[dev->probe_class](dev);
        }
    } else {
        DEBUG_PRINT("[CoreUsb] no class driver claimed this device\r\n");
    }

fail:
    // Unified failure cleanup: tear down the controller-side slot/address before
    // returning the bus address and enum slot to their pools, so the address can
    // never be reused while a stale controller mapping exists.
    if (dev != NULL) {
        int cleanup_addr = addr_assigned ? addr : 0;
        if (dev->hc != NULL && dev->hc->handlers.disconnect != NULL)
            dev->hc->handlers.disconnect(dev->hc->state, cleanup_addr);
        free_enum_device(dev);
    } else {
        if (hc->handlers.disconnect != NULL)
            hc->handlers.disconnect(hc->state, addr_assigned ? addr : 0);
        if (addr >= 1 && addr <= 127)
            free_address(addr);
    }
    return -1;
}

int usb_port_connected(void *hc_handle, int port, usb_speed_t speed) {
    if (hc_handle == NULL)
        return -1;
    if (port_has_active_device(hc_handle, 0 /*root port*/, port)) {
        DEBUG_PRINT("[CoreUsb] root port already enumerated\r\n");
        return 0;
    }
    return enum_on_port(hc_handle, 0 /*root port, no parent hub*/, port, speed);
}

// Tear down every device matching (hc_handle, parent_addr, port): run the class
// driver's remove callback, then the HC's per-device teardown, then reclaim the
// slot + address. Only CLAIMED slots are torn down; ENUMERATING slots record a
// deferred disconnect so enum_on_port aborts/cleans up when it reaches a safe
// point.
static void disconnect_on_port(void *hc_handle, int parent_addr, int port) {
    for (int i = 0; i < MAX_ENUM_DEVICES; i++) {
        usb_enum_device_t *dev = &enum_devices[i];
        bool claim = false;
        local_spinlock_lock(&enum_lock);
        if (dev->hc_handle == hc_handle &&
            dev->parent_addr == parent_addr &&
            dev->port == port) {
            if (dev->slot_state == usb_enum_slot_claimed) {
                dev->slot_state = usb_enum_slot_disconnecting;
                claim = true;
            } else if (dev->slot_state == usb_enum_slot_enumerating) {
                dev->disconnect_pending = true;
            }
        }
        local_spinlock_unlock(&enum_lock);
        if (!claim)
            continue;

        DEBUG_PRINT("[CoreUsb] device disconnected; tearing down\r\n");
        uint8_t cls = dev->probe_class;
        if (class_removes[cls] != NULL)
            class_removes[cls](dev);
        if (dev->hc != NULL && dev->hc->handlers.disconnect != NULL)
            dev->hc->handlers.disconnect(dev->hc->state, dev->address);
        free_enum_device(dev);
    }
}

void usb_port_disconnected(void *hc_handle, int port) {
    disconnect_on_port(hc_handle, 0, port);
}

void usb_dev_disconnect_downstream(usb_enum_device_t *hub, int port) {
    if (hub == NULL)
        return;
    disconnect_on_port(hub->hc_handle, hub->address, port);
}
