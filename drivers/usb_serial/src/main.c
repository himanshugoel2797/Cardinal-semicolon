/**
 * Copyright (c) 2026 Himanshu Goel
 *
 * This software is released under the MIT License.
 * https://opensource.org/licenses/MIT
 *
 * USB-serial (FTDI) driver. Brings up an FTDI-based USB-serial adapter (QEMU's
 * `usb-serial`, VID 0x0403) and exposes it as a plain blocking byte channel.
 *
 * FTDI: two bulk endpoints; every bulk-IN packet is prefixed with 2 status bytes
 * (modem/line status) which are stripped.
 *
 * The adapter is offered to SysGdb via its transport-registration API
 * (gdb_register_transport): this driver provides only getc/putc/poll and carries
 * no GDB protocol knowledge -- SysGdb owns the RSP protocol and the async
 * break-in decision.
 *
 * The dependency on SysGdb is OPTIONAL: the driver resolves the two SysGdb hooks
 * by name at runtime (symboldb_findfunc) rather than linking them, so it has no
 * undefined SysGdb symbols and loads fine in a build with no debugger. If SysGdb
 * is absent the adapter simply comes up idle (no consumer yet); a future generic
 * serial-registration server would give it one.
 */

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <types.h>
#include <cardinal/local_spinlock.h>

#include "CoreUsb/usb.h"
#include "SysGdb/gdb.h"  // gdb_transport_t (type only -- no symbol is imported)
#include "SysDebug/csmux.h"  // CSMUX byte-transport registration (harness mode)
#include "SysTaskMgr/task.h"
#include "boot_information.h" // GetBootInfo: detect the harness cmdline token
#include "symbol_db.h"   // symboldb_findfunc: resolve SysGdb hooks optionally

#define FTDI_VID 0x0403

// FTDI vendor control requests.
#define FTDI_REQ_RESET 0x00
#define FTDI_REQ_SET_MODEM_CTRL 0x01
#define FTDI_REQ_SET_BAUDRATE 0x03

#define MAX_FTDI 4

typedef struct {
    usb_enum_device_t *dev;
    int in_ep, out_ep;
    int in_mps, out_mps;
    bool in_use;
    cs_id task;
    volatile bool stop;     // remove() requests the pump task to exit
    volatile bool stopped;  // pump task acknowledges it has exited
    int lock;               // guards RX ring + USB bulk access
    // RX byte FIFO (data bytes only; FTDI status bytes already stripped).
    uint8_t ring[256];
    int rhead, rtail;
} ftdi_dev_t;

// Small per-device table: multiple adapters can coexist without clobbering each
// other's state.
static ftdi_dev_t ftdi_devs[MAX_FTDI];
static ftdi_dev_t *csmux_owner = NULL;

// SysGdb hooks, resolved by name at runtime so the link is optional (NULL when
// SysGdb is not loaded). gdb_transport_t is just a type from the header.
static void (*gdb_register_transport_fn)(const gdb_transport_t *) = NULL;
static void (*gdb_unregister_transport_fn)(const gdb_transport_t *) = NULL;
static int (*gdb_poll_breakin_fn)(void) = NULL;

static void resolve_gdb_hooks(void) {
    Elf64_Shdr *h;
    Elf64_Sym *s;
    if (symboldb_findfunc("gdb_register_transport", &h, &s) == 0)
        gdb_register_transport_fn = (void (*)(const gdb_transport_t *))s->st_value;
    if (symboldb_findfunc("gdb_unregister_transport", &h, &s) == 0)
        gdb_unregister_transport_fn = (void (*)(const gdb_transport_t *))s->st_value;
    if (symboldb_findfunc("gdb_poll_breakin", &h, &s) == 0)
        gdb_poll_breakin_fn = (int (*)(void))s->st_value;
}

// Take f->lock with interrupts off so a USB transfer cannot task_yield while
// holding it (another task spinning on the raw lock would otherwise deadlock).
static void ftdi_lock(ftdi_dev_t *f, int *if_state) {
    *if_state = cli();
    local_spinlock_lock(&f->lock);
}

static void ftdi_unlock(ftdi_dev_t *f, int if_state) {
    local_spinlock_unlock(&f->lock);
    sti(if_state);
}

// Pull one bulk-IN packet from the device; push its data bytes (after the 2
// FTDI status bytes) into the RX ring. Returns the number of data bytes added,
// or <0 on transport error. Caller holds f->lock.
static int ftdi_fill_locked(ftdi_dev_t *f) {
    if (!f->in_use || f->stop || f->dev == NULL)
        return -1;
    uint8_t buf[64];
    int n = f->in_mps > (int)sizeof(buf) ? (int)sizeof(buf) : f->in_mps;
    if (n <= 0)
        n = (int)sizeof(buf);
    int r = usb_dev_bulk(f->dev, f->in_ep, f->in_mps, buf, n, 1);
    if (r < 0)
        return r;
    if (r > n)
        r = n;
    int added = 0;
    for (int i = 2; i < r; i++) {  // skip the 2 status bytes
        int next = (f->rhead + 1) % (int)sizeof(f->ring);
        if (next == f->rtail)
            break;  // ring full
        f->ring[f->rhead] = buf[i];
        f->rhead = next;
        added++;
    }
    return added;
}

static int ftdi_fill(ftdi_dev_t *f) {
    int if_state;
    ftdi_lock(f, &if_state);
    int r = ftdi_fill_locked(f);
    ftdi_unlock(f, if_state);
    return r;
}

// gdb_transport_t callbacks. `state` is the ftdi_dev_t*.
static int ftdi_getc(void *state) {
    ftdi_dev_t *f = (ftdi_dev_t *)state;
    int idle = 0;
    while (1) {
        int if_state;
        ftdi_lock(f, &if_state);
        if (!f->in_use || f->stop || f->dev == NULL) {
            ftdi_unlock(f, if_state);
            return -1;
        }
        if (f->rtail == f->rhead) {
            int r = ftdi_fill_locked(f);
            if (r < 0) {
                ftdi_unlock(f, if_state);
                return -1;
            }
        }
        if (f->rtail != f->rhead) {
            uint8_t c = f->ring[f->rtail];
            f->rtail = (f->rtail + 1) % (int)sizeof(f->ring);
            ftdi_unlock(f, if_state);
            return c;
        }
        int irq_was_on = if_state;
        ftdi_unlock(f, if_state);
        if (!irq_was_on) {
            // Called with interrupts off (e.g. from the GDB stub): avoid an
            // unbounded CPU spin; retry a few times then report no data.
            if (++idle >= 8)
                return -1;
            for (volatile int d = 0; d < 256; d++)
                ;
        } else {
            task_yield();
        }
    }
}

static void ftdi_putc(void *state, int c) {
    ftdi_dev_t *f = (ftdi_dev_t *)state;
    uint8_t b = (uint8_t)c;
    int if_state;
    ftdi_lock(f, &if_state);
    if (f->in_use && !f->stop && f->dev != NULL)
        usb_dev_bulk(f->dev, f->out_ep, f->out_mps, &b, 1, 0);
    ftdi_unlock(f, if_state);
}

// Non-blocking poll for async break-in: pump one bulk-IN packet, report whether
// any data bytes arrived. SysGdb decides what to do with that.
static int ftdi_poll(void *state) {
    return ftdi_fill((ftdi_dev_t *)state);
}

// CSMUX byte-transport callbacks (harness mode). getb is non-blocking: drain the
// RX ring, pulling one bulk-IN packet if empty, and return -1 when nothing is
// available. write sends a whole CSMUX frame as bulk-OUT, chunked to the endpoint
// max packet -- one transfer batch rather than the per-byte transfers a naive
// putc loop would do. Neither logs (so they never re-enter csmux_send).
static int ftdi_getb(void *state) {
    ftdi_dev_t *f = (ftdi_dev_t *)state;
    int if_state;
    ftdi_lock(f, &if_state);
    int ret = -1;
    if (f->in_use && !f->stop && f->dev != NULL) {
        if (f->rtail == f->rhead)
            ftdi_fill_locked(f);
        if (f->rtail != f->rhead) {
            ret = (int)f->ring[f->rtail];
            f->rtail = (f->rtail + 1) % (int)sizeof(f->ring);
        }
    }
    ftdi_unlock(f, if_state);
    return ret;
}

static void ftdi_write(void *state, const uint8_t *buf, uint32_t len) {
    ftdi_dev_t *f = (ftdi_dev_t *)state;
    int if_state;
    ftdi_lock(f, &if_state);
    if (f->in_use && !f->stop && f->dev != NULL) {
        int mps = f->out_mps > 0 ? f->out_mps : 64;
        uint32_t off = 0;
        while (off < len) {
            int chunk = (int)(len - off);
            if (chunk > mps)
                chunk = mps;
            int r = usb_dev_bulk(f->dev, f->out_ep, f->out_mps,
                                 (void *)(buf + off), chunk, 0);
            if (r < 0)
                break;
            off += (uint32_t)chunk;
        }
    }
    ftdi_unlock(f, if_state);
}

// Safe fallback transport installed when the active FTDI adapter is removed so
// CSMUX never dereferences a stale device pointer.
static void ftdi_csmux_noop_write(void *state, const uint8_t *buf, uint32_t len) {
    (void)state;
    (void)buf;
    (void)len;
}

static int ftdi_csmux_noop_getb(void *state) {
    (void)state;
    return -1;
}

static void ftdi_clear_csmux(void) {
    csmux_transport_t t = {
        .write = ftdi_csmux_noop_write,
        .getb = ftdi_csmux_noop_getb,
        .state = NULL,
    };
    csmux_set_transport(&t);
}

static void ftdi_unregister_gdb(ftdi_dev_t *f) {
    if (gdb_unregister_transport_fn != NULL) {
        gdb_transport_t transport = {
            .getc = ftdi_getc,
            .putc = ftdi_putc,
            .poll = ftdi_poll,
            .state = f,
        };
        gdb_unregister_transport_fn(&transport);
    }
}

static void ftdi_ctrl(usb_enum_device_t *dev, uint8_t req, uint16_t val, uint16_t idx) {
    usb_setup_packet_t s = {0x40, req, val, idx, 0};
    usb_dev_control(dev, &s, NULL, 0);
}

// USB bulk-IN has no "byte arrived" IRQ, so a consumer that needs async break-in
// (SysGdb's Ctrl-C) has to poll. This task is that pump: it just hands control to
// gdb_poll_breakin(), which pumps our transport and owns the entire break-in
// decision. The driver itself stays GDB-agnostic. We only hold the USB lock
// inside the per-poll bulk transfer, and in-stub transfers run with interrupts
// off where xhci_wait self-pumps the event ring, so the session does not
// deadlock on the USB lock.
static void usb_serial_pump(void *arg) {
    ftdi_dev_t *f = (ftdi_dev_t *)arg;
    while (!f->stop) {
        if (gdb_poll_breakin_fn != NULL)
            gdb_poll_breakin_fn();
        task_yield();
    }
    f->stopped = true;  // hand off: remove() may now reclaim the device
    task_end_kernel(task_current());
}

static int usb_serial_probe(usb_enum_device_t *dev) {
    const usb_device_descriptor_t *d = usb_dev_descriptor(dev);
    if (d == NULL || d->idVendor != FTDI_VID) {
        DEBUG_PRINT("[usb_serial] not an FTDI device; not claiming\r\n");
        return -1;
    }
    int in_mps = 0, out_mps = 0;
    int in_ep = usb_dev_find_endpoint(dev, 2 /*bulk*/, 1 /*IN*/, &in_mps);
    int out_ep = usb_dev_find_endpoint(dev, 2 /*bulk*/, 0 /*OUT*/, &out_mps);
    if (in_ep < 0 || out_ep < 0) {
        DEBUG_PRINT("[usb_serial] missing bulk endpoints\r\n");
        return -1;
    }

    ftdi_dev_t *f = NULL;
    for (int i = 0; i < MAX_FTDI; i++)
        if (!ftdi_devs[i].in_use) {
            f = &ftdi_devs[i];
            break;
        }
    if (f == NULL) {
        DEBUG_PRINT("[usb_serial] no free FTDI slot\r\n");
        return -1;
    }

    memset(f, 0, sizeof(*f));
    f->dev = dev;
    f->in_ep = in_ep;
    f->out_ep = out_ep;
    f->in_mps = in_mps > 0 ? in_mps : 64;
    f->out_mps = out_mps > 0 ? out_mps : 64;
    f->stop = false;
    f->stopped = false;
    f->task = 0;
    f->lock = 0;
    f->in_use = true;

    // Reset + assert DTR/RTS + set 115200 (divisor 0x001A for the FT232 base
    // clock; QEMU ignores the rate but real hardware needs it).
    ftdi_ctrl(dev, FTDI_REQ_RESET, 0, 1);
    ftdi_ctrl(dev, FTDI_REQ_SET_MODEM_CTRL, 0x0303, 1);  // DTR+RTS on
    ftdi_ctrl(dev, FTDI_REQ_SET_BAUDRATE, 0x001A, 0);

    // Harness mode (kernel cmdline "cardinal.harness"): this FTDI link is the one
    // wire the in-OS test harness drives, so route the whole CSMUX mux over it.
    // GDB then rides CSMUX channel 2 and SysTest's gdb_pump drives async break-in,
    // so we register no direct GDB transport and start no pump here. This is the
    // real-hardware path: log + control + GDB all share the single adapter.
    CardinalBootInfo *bi = GetBootInfo();
    if (bi != NULL && strstr(bi->Cmdline, "cardinal.harness") != NULL) {
        csmux_transport_t t = {
            .write = ftdi_write,
            .getb = ftdi_getb,
            .state = f,
        };
        csmux_set_transport(&t);
        csmux_owner = f;
        DEBUG_PRINT("[usb_serial] FTDI up; routed into CSMUX (harness mode)\r\n");
        return 0;
    }

    // Otherwise: if SysGdb is present, offer this adapter to it as a byte transport
    // and start the pump that lets GDB's async Ctrl-C break in (USB bulk has no RX
    // IRQ). SysGdb owns all GDB protocol; we only provide byte I/O. If SysGdb is
    // absent the adapter just comes up idle.
    resolve_gdb_hooks();
    if (gdb_register_transport_fn != NULL) {
        gdb_transport_t transport = {
            .getc = ftdi_getc,
            .putc = ftdi_putc,
            .poll = ftdi_poll,
            .state = f,
        };
        gdb_register_transport_fn(&transport);
        if (task_create_kernel("usb_serial_pump", task_permissions_kernel, &f->task) != CS_OK) {
            ftdi_unregister_gdb(f);
            f->in_use = false;
            f->dev = NULL;
            return -1;
        }
        if (task_start_kernel(f->task, usb_serial_pump, f) != CS_OK) {
            task_end_kernel(f->task);
            f->task = 0;
            ftdi_unregister_gdb(f);
            f->in_use = false;
            f->dev = NULL;
            return -1;
        }
        DEBUG_PRINT("[usb_serial] FTDI up; offered as GDB transport (connect GDB to attach)\r\n");
    } else {
        DEBUG_PRINT("[usb_serial] FTDI up; SysGdb not loaded, adapter idle\r\n");
    }
    return 0;
}

static void usb_serial_remove(usb_enum_device_t *dev) {
    for (int i = 0; i < MAX_FTDI; i++) {
        ftdi_dev_t *f = &ftdi_devs[i];
        if (!f->in_use || f->dev != dev)
            continue;
        f->stop = true;
        // Stop the pump (if one was started) and wait for it to exit.
        if (f->task != 0) {
            while (!f->stopped)
                task_yield();
            f->task = 0;
        }
        // Revert the GDB channel to COM2 so the stub never talks over a dead adapter.
        ftdi_unregister_gdb(f);
        // In harness mode, replace our transport so CSMUX never calls back into
        // this (now unplugged) device state.
        if (csmux_owner == f) {
            ftdi_clear_csmux();
            csmux_owner = NULL;
        }
        int if_state;
        ftdi_lock(f, &if_state);
        f->dev = NULL;
        f->in_use = false;
        ftdi_unlock(f, if_state);
        DEBUG_PRINT("[usb_serial] device removed\r\n");
    }
}

int module_init() {
    memset(ftdi_devs, 0, sizeof(ftdi_devs));
    csmux_owner = NULL;
    // FTDI is vendor-specific (interface class 0xFF); the probe filters by VID.
    usb_register_class_driver(0xFF, usb_serial_probe, usb_serial_remove);
    DEBUG_PRINT("[usb_serial] registered FTDI USB-serial class driver\r\n");
    return 0;
}
