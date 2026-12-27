/**
 * Copyright (c) 2026 Himanshu Goel
 *
 * This software is released under the MIT License.
 * https://opensource.org/licenses/MIT
 *
 * xHCI (USB 3) host-controller driver. Implements the CoreUsb transfer backend
 * (control/interrupt/bulk) so the existing enumeration layer and class drivers
 * (HID, mass storage, hub) work over xHCI unchanged.
 *
 * xHCI manages addressing via commands (Enable Slot / Address Device) and slots,
 * which does not match CoreUsb's UHCI-style "software sends SET_ADDRESS" model.
 * The adapter: on port connect we Enable Slot + Address Device(BSR=1) so EP0 is
 * usable at the default address, then run CoreUsb enumeration; the control
 * handler intercepts SET_ADDRESS and issues Address Device(BSR=0) (xHCI assigns
 * the wire address; CoreUsb's address is just a handle we map to the slot).
 * Non-control endpoints are configured lazily on first transfer.
 */

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <cardinal/local_spinlock.h>

#include "SysVirtualMemory/vmem.h"
#include "SysPhysicalMemory/phys_mem.h"
#include "SysTaskMgr/task.h"
#include "pci/pci_irq.h"
#include "SysTimer/timer.h"
#include "CoreUsb/usb.h"

#include "xhci.h"

static xhci_ctrl_state_t *instances = NULL;
static int instance_lock = 0;

static int xhci_address_device(xhci_ctrl_state_t *s, xhci_slot_t *sl, int bsr);
static void xhci_free_slot_mem(xhci_slot_t *sl);
static void xhci_ring_free(xhci_ring_t *r);
static void xhci_enum_release(xhci_ctrl_state_t *s);

// ---- MMIO accessors ----
static inline uint32_t rd32(volatile uint8_t *b, uint32_t off) { return *(volatile uint32_t *)(b + off); }
static inline void wr32(volatile uint8_t *b, uint32_t off, uint32_t v) { *(volatile uint32_t *)(b + off) = v; }
static inline uint64_t rd64(volatile uint8_t *b, uint32_t off) { return *(volatile uint64_t *)(b + off); }
static inline void wr64(volatile uint8_t *b, uint32_t off, uint64_t v) { *(volatile uint64_t *)(b + off) = v; }

// Allocate one zeroed, 32-bit, uncached DMA page; returns virt and writes phys.
// On failure *phys_out is cleared so callers never see a stale physical address.
static uint8_t *alloc_page(uintptr_t *phys_out) {
    if (phys_out != NULL)
        *phys_out = 0;
    uintptr_t p = physmem_alloc(0, 0, physmem_alloc_flags_32bit | physmem_alloc_flags_data | physmem_alloc_flags_zero, KiB(4));
    if (p == PHYSMEM_NO_ALLOC)
        return NULL;
    uint8_t *v = (uint8_t *)vmem_phystovirt((intptr_t)p, KiB(4), vmem_flags_uncached | vmem_flags_kernel | vmem_flags_rw);
    if (v == NULL) {
        physmem_free(p, KiB(4));
        return NULL;
    }
    if (phys_out != NULL)
        *phys_out = p;
    return v;
}

// ---- TRB ring ----
static void xhci_ring_free(xhci_ring_t *r) {
    if (r->trbs != NULL)
        physmem_free(r->phys, KiB(4));
    r->trbs = NULL;
    r->phys = 0;
    r->enqueue = 0;
    r->cycle = 1;
}

static int ring_init(xhci_ring_t *r) {
    memset(r, 0, sizeof(*r));
    uintptr_t phys = 0;
    r->trbs = (xhci_trb_t *)alloc_page(&phys);
    if (r->trbs == NULL)
        return -1;
    r->phys = phys;
    r->enqueue = 0;
    r->cycle = 1;
    // Permanent Link TRB at the last slot, back to the start, Toggle Cycle.
    xhci_trb_t *link = &r->trbs[XHCI_RING_SIZE - 1];
    link->parameter = phys;
    link->status = 0;
    link->control = XHCI_TRB_SET_TYPE(TRB_LINK) | (1 << 1) /*TC*/;
    return 0;
}

// Push a TRB; returns its physical address. Handles the link/wrap.
static uintptr_t ring_push(xhci_ring_t *r, uint64_t param, uint32_t status, uint32_t control) {
    xhci_trb_t *t = &r->trbs[r->enqueue];
    uintptr_t tphys = r->phys + (uintptr_t)r->enqueue * sizeof(xhci_trb_t);
    t->parameter = param;
    t->status = status;
    control = (control & ~XHCI_TRB_CYCLE) | (r->cycle ? XHCI_TRB_CYCLE : 0);
    t->control = control;

    r->enqueue++;
    if (r->enqueue == XHCI_RING_SIZE - 1) {
        // Reached the Link TRB: set its cycle to the producer cycle, wrap, toggle.
        xhci_trb_t *link = &r->trbs[XHCI_RING_SIZE - 1];
        link->control = XHCI_TRB_SET_TYPE(TRB_LINK) | (1 << 1) |
                        (r->cycle ? XHCI_TRB_CYCLE : 0);
        r->enqueue = 0;
        r->cycle ^= 1;
    }
    return tphys;
}

// Current producer dequeue pointer + DCS for the next TRB on this ring.
static uint64_t ring_dequeue(xhci_ring_t *r) {
    uint64_t p = (uint64_t)r->phys + (uint64_t)r->enqueue * (uint64_t)sizeof(xhci_trb_t);
    if (r->cycle)
        p |= 1ULL;
    return p;
}

// ---- Event ring ----
// Pop the next event if one is available (cycle matches). Returns 1 + fills out.
static int next_event(xhci_ctrl_state_t *s, xhci_trb_t *out) {
    xhci_trb_t *e = &s->event_ring[s->event_idx];
    if (((e->control & XHCI_TRB_CYCLE) ? 1 : 0) != s->event_cycle)
        return 0;
    *out = *e;
    s->event_idx++;
    if (s->event_idx == XHCI_RING_SIZE) {
        s->event_idx = 0;
        s->event_cycle ^= 1;
    }
    // Advance ERDP (with EHB clear) to the new dequeue position.
    uintptr_t erdp = s->event_ring_phys + (uintptr_t)s->event_idx * sizeof(xhci_trb_t);
    wr64(s->rt, XHCI_RT_IR0 + XHCI_IR_ERDP, erdp | (1 << 3) /*EHB clear write*/);
    return 1;
}

// Drain the event ring into the small software event queue. Port-status (and
// any other) events are consumed (ports are handled by the poll task reading
// PORTSC). Caller must hold event_lock with interrupts off (or be the ISR,
// which already runs IRQs-off).
static void xhci_drain_events(xhci_ctrl_state_t *s) {
    xhci_trb_t ev;
    while (next_event(s, &ev)) {
        int t = XHCI_TRB_TYPE(ev.control);
        if (t == TRB_EVENT_CMD_COMPLETE || t == TRB_EVENT_TRANSFER) {
            int next = (s->evq_tail + 1) % XHCI_EVENT_QUEUE_SIZE;
            if (next == s->evq_head)
                s->evq_head = (s->evq_head + 1) % XHCI_EVENT_QUEUE_SIZE;  // drop oldest
            s->event_q[s->evq_tail] = ev;
            s->evq_tail = next;
        }
    }
}

static inline int irqs_on(void) {
    uint64_t f;
    __asm__ volatile("pushfq; pop %0" : "=r"(f));
    return (int)((f >> 9) & 1);
}

// Discard any stale completion events before submitting a new operation.
static void xhci_flush_events(xhci_ctrl_state_t *s) {
    int cli_state = cli();
    local_spinlock_lock(&s->event_lock);
    xhci_drain_events(s);
    s->evq_head = 0;
    s->evq_tail = 0;
    local_spinlock_unlock(&s->event_lock);
    sti(cli_state);
}

// Wait for the outstanding operation's completion event. Interrupt-accelerated:
// the MSI ISR drains the ring into the event queue; we also drain it ourselves
// (under event_lock, IRQs off) so it still completes if an interrupt is missed
// or interrupts are disabled (e.g. from the GDB stub). Matching is done under
// event_lock by type/slot (and, when supplied, the expected TRB pointer) so a
// stale event cannot satisfy the wrong operation. Yields between polls when
// interrupts are enabled.
static int xhci_wait(xhci_ctrl_state_t *s, int type, int slot,
                     const uintptr_t *trbs, int ntrbs,
                     xhci_trb_t *out, uint64_t timeout_ns) {
    timer_timeout_t to;
    timer_timeout_start(&to, timeout_ns);
    while (1) {
        int found = 0;
        xhci_trb_t ev;
        int cli_state = cli();
        local_spinlock_lock(&s->event_lock);
        xhci_drain_events(s);
        while (s->evq_head != s->evq_tail) {
            xhci_trb_t cand = s->event_q[s->evq_head];
            s->evq_head = (s->evq_head + 1) % XHCI_EVENT_QUEUE_SIZE;
            int etype = XHCI_TRB_TYPE(cand.control);
            int eslot = (cand.control >> 24) & 0xFF;
            if (etype != type || (slot >= 0 && eslot != slot))
                continue;  // stale/mismatched event: drop
            if (trbs != NULL && ntrbs > 0) {
                uintptr_t evp = (uintptr_t)(cand.parameter & ~(uint64_t)0xF);
                int match = 0;
                for (int i = 0; i < ntrbs; i++)
                    if ((trbs[i] & ~(uintptr_t)0xF) == evp) {
                        match = 1;
                        break;
                    }
                if (!match)
                    continue;  // stale event from an older transfer
            }
            ev = cand;
            found = 1;
            break;
        }
        local_spinlock_unlock(&s->event_lock);
        sti(cli_state);

        if (found) {
            if (out != NULL)
                *out = ev;
            return XHCI_CC(ev.status);
        }
        if (irqs_on())
            task_yield();
        if (timer_timeout_expired(&to))
            break;
    }
    return -1;
}

// MSI interrupt handler: ack and drain only the xHCI instance owning `vector`.
static void xhci_isr(int vector) {
    for (xhci_ctrl_state_t *s = instances; s != NULL; s = s->next) {
        if (s->irq_vector != vector)
            continue;
        uint32_t sts = rd32(s->op, XHCI_OP_USBSTS);
        if (sts & XHCI_USBSTS_EINT)
            wr32(s->op, XHCI_OP_USBSTS, XHCI_USBSTS_EINT);  // W1C
        uint32_t iman = rd32(s->rt, XHCI_RT_IR0 + XHCI_IR_IMAN);
        if (iman & XHCI_IMAN_IP)
            wr32(s->rt, XHCI_RT_IR0 + XHCI_IR_IMAN, iman | XHCI_IMAN_IP);  // W1C IP, keep IE
        local_spinlock_lock(&s->event_lock);
        xhci_drain_events(s);
        local_spinlock_unlock(&s->event_lock);
    }
}

static int xhci_command(xhci_ctrl_state_t *s, uint64_t param, uint32_t control, xhci_trb_t *out) {
    xhci_flush_events(s);
    uintptr_t cmd_trb = ring_push(&s->cmd_ring, param, 0, control);
    __sync_synchronize();
    s->db[0] = 0;  // ring command doorbell
    return xhci_wait(s, TRB_EVENT_CMD_COMPLETE, -1, &cmd_trb, 1, out, 400000000ULL);
}

// ---- Context helpers ----
static uint32_t *slot_ctx(xhci_ctrl_state_t *s, uint8_t *input_ctx) {
    return (uint32_t *)(input_ctx + s->ctx_size);  // after the Input Control Context
}
static uint32_t *ep_ctx(xhci_ctrl_state_t *s, uint8_t *input_ctx, int dci) {
    return (uint32_t *)(input_ctx + s->ctx_size * (1 + dci));
}

static int speed_to_mps0(int xhci_speed) {
    if (xhci_speed == 4)
        return 512;  // super
    if (xhci_speed == 3)
        return 64;  // high
    return 8;       // low/full (safe minimum)
}

// Recover an endpoint after a failed/timed-out transfer and move its dequeue
// pointer to the current producer position (skipping the stale TRBs) so
// subsequent transfers can proceed without re-executing old requests.
static int xhci_recover_endpoint(xhci_ctrl_state_t *s, xhci_slot_t *sl, int dci, int halted) {
    xhci_trb_t out;
    int cc;
    if (halted) {
        cc = xhci_command(s, 0,
                          XHCI_TRB_SET_TYPE(TRB_RESET_ENDPOINT) |
                              ((uint32_t)dci << 16) | ((uint32_t)sl->slot_id << 24),
                          &out);
        if (cc != XHCI_CC_SUCCESS)
            return -1;
    } else {
        // Timeout/error with the endpoint still running: stop it so the pending
        // TRB is cancelled before we skip past it.
        cc = xhci_command(s, 0,
                          XHCI_TRB_SET_TYPE(TRB_STOP_ENDPOINT) |
                              ((uint32_t)dci << 16) | ((uint32_t)sl->slot_id << 24),
                          &out);
        if (cc != XHCI_CC_SUCCESS) {
            cc = xhci_command(s, 0,
                              XHCI_TRB_SET_TYPE(TRB_RESET_ENDPOINT) |
                                  ((uint32_t)dci << 16) | ((uint32_t)sl->slot_id << 24),
                              &out);
            if (cc != XHCI_CC_SUCCESS)
                return -1;
        }
    }
    uint64_t deq = ring_dequeue(&sl->ep[dci].ring);
    cc = xhci_command(s, deq,
                      XHCI_TRB_SET_TYPE(TRB_SET_DEQUEUE) |
                          ((uint32_t)dci << 16) | ((uint32_t)sl->slot_id << 24),
                      &out);
    return (cc == XHCI_CC_SUCCESS) ? 0 : -1;
}

// ---- Endpoint transfer ring setup (Configure Endpoint) ----
static int configure_endpoint(xhci_ctrl_state_t *s, xhci_slot_t *sl, int dci, int ep_type, int mps) {
    if (dci <= 0 || dci >= 32)
        return -1;
    if (sl->ep[dci].configured)
        return 0;

    if (ring_init(&sl->ep[dci].ring) != 0)
        return -1;

    uintptr_t in_phys = 0;
    uint8_t *input = alloc_page(&in_phys);
    if (input == NULL) {
        xhci_ring_free(&sl->ep[dci].ring);
        return -1;
    }

    // Input Control Context: add slot (A0) + this endpoint (A<dci>).
    uint32_t *icc = (uint32_t *)input;
    icc[1] = (1u << 0) | (1u << dci);  // add flags

    // Slot context: preserve all current fields (route/speed/hub/root port) from
    // the output device context, and only grow Context Entries so configuring a
    // lower DCI never drops a higher endpoint.
    uint32_t *sc = slot_ctx(s, input);
    if (sl->dev_ctx != NULL) {
        memcpy(sc, sl->dev_ctx, (size_t)s->ctx_size);
    } else {
        memset(sc, 0, (size_t)s->ctx_size);
        sc[1] = (uint32_t)sl->root_port << 16;
    }
    uint32_t entries = (sc[0] >> 27) & 0x1Fu;
    if ((uint32_t)dci > entries)
        entries = (uint32_t)dci;
    sc[0] = (sc[0] & ~(0x1Fu << 27)) | (entries << 27);

    // Endpoint context.
    uint32_t *ec = ep_ctx(s, input, dci);
    ec[1] = ((uint32_t)ep_type << 3) | (3 << 1) | ((uint32_t)mps << 16);
    uint64_t trdp = ring_dequeue(&sl->ep[dci].ring);
    ec[2] = (uint32_t)trdp;
    ec[3] = (uint32_t)(trdp >> 32);
    ec[4] = (uint32_t)(mps & 0xFFFF);  // average TRB length hint

    xhci_trb_t out;
    int cc = xhci_command(s, in_phys,
                          XHCI_TRB_SET_TYPE(TRB_CONFIGURE_ENDPOINT) | ((uint32_t)sl->slot_id << 24),
                          &out);
    physmem_free(in_phys, KiB(4));
    if (cc != XHCI_CC_SUCCESS) {
        xhci_ring_free(&sl->ep[dci].ring);
        return -1;
    }
    sl->ep[dci].configured = 1;
    return 0;
}

// ---- Transfers ----
static int do_control(xhci_ctrl_state_t *s, xhci_slot_t *sl, const usb_setup_packet_t *setup,
                      void *data, int data_len) {
    if (data_len < 0 || data_len > XHCI_BOUNCE_MAX)
        return -1;
    int is_read = (setup->bmRequestType & USB_REQ_DIR_IN) != 0;
    uint64_t setup_param;
    memcpy(&setup_param, setup, 8);

    int trt = (data_len == 0) ? 0 : (is_read ? 3 : 2);

    xhci_flush_events(s);
    uintptr_t trbs[3];
    int ntrbs = 0;

    // Setup stage (immediate data).
    trbs[ntrbs++] = ring_push(&sl->ep[1].ring, setup_param, 8 /*TRB len*/,
                              XHCI_TRB_SET_TYPE(TRB_SETUP) | (1 << 6) /*IDT*/ | ((uint32_t)trt << 16));

    // Data stage.
    if (data_len > 0) {
        if (!is_read && data != NULL)
            memcpy(s->bounce_virt, data, (size_t)data_len);
        trbs[ntrbs++] = ring_push(&sl->ep[1].ring, s->bounce_phys, (uint32_t)data_len,
                                  XHCI_TRB_SET_TYPE(TRB_DATA) | (is_read ? (1 << 16) : 0));
    }

    // Status stage: IN unless there was an IN data stage (which uses OUT).
    int status_dir = (data_len > 0 && is_read) ? 0 : 1;
    trbs[ntrbs++] = ring_push(&sl->ep[1].ring, 0, 0,
                              XHCI_TRB_SET_TYPE(TRB_STATUS) | (status_dir ? (1 << 16) : 0) | (1 << 5) /*IOC*/);

    __sync_synchronize();
    s->db[sl->slot_id] = 1;  // ring EP0 doorbell (DCI 1)

    xhci_trb_t out;
    int cc = xhci_wait(s, TRB_EVENT_TRANSFER, sl->slot_id, trbs, ntrbs, &out, 400000000ULL);
    if (cc != XHCI_CC_SUCCESS && cc != XHCI_CC_SHORT_PACKET) {
        xhci_recover_endpoint(s, sl, 1, cc > 0);
        return -1;
    }

    int residual = (int)(out.status & 0xFFFFFFu);
    int got = data_len - residual;
    if (got < 0)
        got = 0;
    if (got > data_len)
        got = data_len;
    if (is_read && data != NULL && got > 0)
        memcpy(data, s->bounce_virt, (size_t)got);
    return got;
}

static int do_data(xhci_ctrl_state_t *s, xhci_slot_t *sl, int dci, int ep_type, int mps,
                   void *data, int len, int dir_in, uint64_t timeout) {
    if (len < 0 || len > XHCI_BOUNCE_MAX)
        return -1;
    if (configure_endpoint(s, sl, dci, ep_type, mps) != 0)
        return -1;
    if (!dir_in && data != NULL && len > 0)
        memcpy(s->bounce_virt, data, (size_t)len);

    xhci_flush_events(s);
    uintptr_t trb = ring_push(&sl->ep[dci].ring, s->bounce_phys, (uint32_t)len,
                              XHCI_TRB_SET_TYPE(TRB_NORMAL) | (1 << 5) /*IOC*/ | (1 << 2) /*ISP*/);
    __sync_synchronize();
    s->db[sl->slot_id] = dci;

    xhci_trb_t out;
    int cc = xhci_wait(s, TRB_EVENT_TRANSFER, sl->slot_id, &trb, 1, &out, timeout);
    if (cc != XHCI_CC_SUCCESS && cc != XHCI_CC_SHORT_PACKET) {
        xhci_recover_endpoint(s, sl, dci, cc > 0);
        return -1;
    }
    int residual = (int)(out.status & 0xFFFFFFu);
    int got = len - residual;
    if (got < 0)
        got = 0;
    if (got > len)
        got = len;
    if (dir_in && data != NULL && got > 0)
        memcpy(data, s->bounce_virt, (size_t)got);
    return got;
}

// ---- CoreUsb handler implementations ----
static int xhci_control(void *hc_state, int dev_addr, usb_speed_t speed, int max_packet,
                        const usb_setup_packet_t *setup, void *data, int data_len) {
    (void)speed;
    (void)max_packet;
    xhci_ctrl_state_t *s = (xhci_ctrl_state_t *)hc_state;
    local_spinlock_lock(&s->lock);

    int slot_id = (dev_addr == 0) ? s->enumerating_slot : s->addr_to_slot[dev_addr & 0xFF];
    int ret = -1;
    if (slot_id > 0 && slot_id <= XHCI_MAX_SLOTS) {
        xhci_slot_t *sl = &s->slots[slot_id];
        // Intercept SET_ADDRESS: xHCI assigns the wire address via Address Device
        // (BSR=0). CoreUsb's requested address is just a handle we map to the slot.
        if (setup->bmRequestType == 0x00 && setup->bRequest == USB_REQ_SET_ADDRESS) {
            ret = (xhci_address_device(s, sl, 0) == 0) ? 0 : -1;
            if (ret == 0) {
                s->addr_to_slot[setup->wValue & 0xFF] = slot_id;
                if (s->enumerating_slot == slot_id) {
                    s->enumerating_slot = 0;
                    xhci_enum_release(s);
                }
            }
        } else {
            ret = do_control(s, sl, setup, data, data_len);
        }
    }

    local_spinlock_unlock(&s->lock);
    return ret;
}

static int xhci_interrupt_in(void *hc_state, int dev_addr, usb_speed_t speed, int endpoint,
                             int max_packet, int data_toggle, void *data, int len) {
    (void)speed;
    (void)data_toggle;
    xhci_ctrl_state_t *s = (xhci_ctrl_state_t *)hc_state;
    local_spinlock_lock(&s->lock);
    int slot_id = s->addr_to_slot[dev_addr & 0xFF];
    int ret = -1;
    if (slot_id > 0) {
        int ep = endpoint & 0xF;
        int dci = ep * 2 + 1;  // IN
        ret = do_data(s, &s->slots[slot_id], dci, EP_TYPE_INTR_IN, max_packet, data, len, 1, 8000000ULL);
    }
    local_spinlock_unlock(&s->lock);
    return ret;
}

static int xhci_bulk(void *hc_state, int dev_addr, int endpoint, int max_packet,
                     int data_toggle, void *data, int len, int dir_in) {
    (void)data_toggle;
    xhci_ctrl_state_t *s = (xhci_ctrl_state_t *)hc_state;
    local_spinlock_lock(&s->lock);
    int slot_id = s->addr_to_slot[dev_addr & 0xFF];
    int ret = -1;
    if (slot_id > 0) {
        int ep = endpoint & 0xF;
        int dci = ep * 2 + (dir_in ? 1 : 0);
        int type = dir_in ? EP_TYPE_BULK_IN : EP_TYPE_BULK_OUT;
        ret = do_data(s, &s->slots[slot_id], dci, type, max_packet, data, len, dir_in, 300000000ULL);
    }
    local_spinlock_unlock(&s->lock);
    return ret;
}

// Address Device command; bsr=1 sets up EP0 without sending SET_ADDRESS.
static int xhci_address_device(xhci_ctrl_state_t *s, xhci_slot_t *sl, int bsr) {
    uintptr_t in_phys = 0;
    uint8_t *input = alloc_page(&in_phys);
    if (input == NULL)
        return -1;
    uint32_t *icc = (uint32_t *)input;
    icc[1] = (1u << 0) | (1u << 1);  // add slot + ep0

    uint32_t *sc = slot_ctx(s, input);
    // dword0: Route String[19:0], Speed[23:20], Context Entries[31:27].
    sc[0] = (sl->route & 0xFFFFF) | ((uint32_t)sl->speed << 20) | ((uint32_t)1 << 27);
    // dword1: Root Hub Port Number[23:16].
    sc[1] = (uint32_t)sl->root_port << 16;

    uint32_t *ec = ep_ctx(s, input, 1);
    int mps0 = speed_to_mps0(sl->speed);
    ec[1] = ((uint32_t)EP_TYPE_CONTROL << 3) | (3 << 1) | ((uint32_t)mps0 << 16);
    // Program EP0 dequeue from the ring's current producer position/cycle, not
    // the ring start: GET_DESCRIPTOR may already have consumed TRBs on EP0.
    uint64_t trdp = ring_dequeue(&sl->ep[1].ring);
    ec[2] = (uint32_t)trdp;
    ec[3] = (uint32_t)(trdp >> 32);
    ec[4] = 8;

    xhci_trb_t out;
    int cc = xhci_command(s, in_phys,
                          XHCI_TRB_SET_TYPE(TRB_ADDRESS_DEVICE) | (bsr ? (1 << 9) : 0) | ((uint32_t)sl->slot_id << 24),
                          &out);
    physmem_free(in_phys, KiB(4));
    return (cc == XHCI_CC_SUCCESS) ? 0 : -1;
}

// Map a CoreUsb usb_speed_t to the xHCI speed id (1=full,2=low,3=high,4=super).
static int uspeed_to_xspeed(usb_speed_t s) {
    return (s == usb_speed_low) ? 2 : (s == usb_speed_high) ? 3 : (s == usb_speed_super) ? 4 : 1;
}

// Serialize the address-0 enumeration phase per controller (the CoreUsb
// control handler only passes dev_addr=0, so only one device may be at address 0
// at a time). Released when SET_ADDRESS succeeds or on disconnect(0).
static void xhci_enum_release(xhci_ctrl_state_t *s) {
    __sync_lock_release(&s->enum_busy);
}

static void xhci_enum_acquire(xhci_ctrl_state_t *s) {
    while (__sync_lock_test_and_set(&s->enum_busy, 1))
        task_yield();
}

static void xhci_disable_slot(xhci_ctrl_state_t *s, int slot_id) {
    xhci_trb_t out;
    xhci_command(s, 0,
                 XHCI_TRB_SET_TYPE(TRB_DISABLE_SLOT) | ((uint32_t)slot_id << 24),
                 &out);
}

static void xhci_release_slot_locked(xhci_ctrl_state_t *s, xhci_slot_t *sl, int slot_id) {
    if (slot_id > 0 && slot_id <= XHCI_MAX_SLOTS) {
        xhci_disable_slot(s, slot_id);
        s->dcbaa[slot_id] = 0;
    }
    xhci_free_slot_mem(sl);
    if (slot_id > 0 && slot_id <= XHCI_MAX_SLOTS)
        memset(sl, 0, sizeof(*sl));
}

// Prepare a slot for a device on a hub's downstream port: Enable Slot + Address
// Device(BSR=1) with the route string derived from the parent hub's slot, so the
// following default-address control transfers reach the new device.
static int xhci_prepare_downstream(void *hc_state, int parent_addr, int parent_port, usb_speed_t speed) {
    xhci_ctrl_state_t *s = (xhci_ctrl_state_t *)hc_state;
    xhci_enum_acquire(s);
    local_spinlock_lock(&s->lock);
    int ret = -1;

    int parent_slot = s->addr_to_slot[parent_addr & 0xFF];
    if (parent_slot > 0 && parent_slot <= XHCI_MAX_SLOTS && s->slots[parent_slot].in_use) {
        xhci_slot_t *psl = &s->slots[parent_slot];
        xhci_trb_t out;
        int cc = xhci_command(s, 0, XHCI_TRB_SET_TYPE(TRB_ENABLE_SLOT), &out);
        if (cc == XHCI_CC_SUCCESS) {
            int slot_id = (out.control >> 24) & 0xFF;
            if (slot_id > 0 && slot_id <= XHCI_MAX_SLOTS) {
                xhci_slot_t *sl = &s->slots[slot_id];
                memset(sl, 0, sizeof(*sl));
                sl->slot_id = slot_id;
                sl->speed = uspeed_to_xspeed(speed);
                sl->root_port = psl->root_port;
                sl->route = psl->route | ((uint32_t)(parent_port & 0xF) << (4 * psl->depth));
                sl->depth = psl->depth + 1;
                sl->in_use = 1;

                sl->dev_ctx = alloc_page(&sl->dev_ctx_phys);
                if (sl->dev_ctx == NULL) {
                    xhci_release_slot_locked(s, sl, slot_id);
                } else {
                    s->dcbaa[slot_id] = sl->dev_ctx_phys;
                    if (ring_init(&sl->ep[1].ring) != 0) {
                        xhci_release_slot_locked(s, sl, slot_id);
                    } else {
                        sl->ep[1].configured = 1;
                        if (xhci_address_device(s, sl, 1) == 0) {
                            s->enumerating_slot = slot_id;
                            ret = 0;
                        } else {
                            xhci_release_slot_locked(s, sl, slot_id);
                        }
                    }
                }
            } else if (slot_id > 0) {
                xhci_disable_slot(s, slot_id);
            }
        }
    }
    if (ret != 0)
        xhci_enum_release(s);
    local_spinlock_unlock(&s->lock);
    return ret;
}

// Mark a device's slot as a hub (Hub bit + Number of Ports) via Configure
// Endpoint, so the controller routes packets to devices behind it.
static int xhci_mark_hub(void *hc_state, int dev_addr, int nports) {
    xhci_ctrl_state_t *s = (xhci_ctrl_state_t *)hc_state;
    local_spinlock_lock(&s->lock);
    int ret = -1;
    int slot_id = s->addr_to_slot[dev_addr & 0xFF];
    if (slot_id > 0 && slot_id <= XHCI_MAX_SLOTS && s->slots[slot_id].in_use) {
        xhci_slot_t *sl = &s->slots[slot_id];
        uintptr_t in_phys = 0;
        uint8_t *input = alloc_page(&in_phys);
        if (input != NULL) {
            uint32_t *icc = (uint32_t *)input;
            icc[1] = (1u << 0);  // add slot context (A0) only
            uint32_t *sc = slot_ctx(s, input);
            if (sl->dev_ctx != NULL)
                memcpy(sc, sl->dev_ctx, (size_t)s->ctx_size);
            else
                memset(sc, 0, (size_t)s->ctx_size);
            sc[0] |= (1u << 26);  // keep route/speed/ctx-entries, set Hub
            sc[1] = (sc[1] & 0x00FFFFFFu) | ((uint32_t)(nports & 0xFF) << 24);  // Number of Ports
            xhci_trb_t out;
            int cc = xhci_command(s, in_phys,
                                  XHCI_TRB_SET_TYPE(TRB_CONFIGURE_ENDPOINT) | ((uint32_t)slot_id << 24), &out);
            physmem_free(in_phys, KiB(4));
            ret = (cc == XHCI_CC_SUCCESS) ? 0 : -1;
        }
    }
    local_spinlock_unlock(&s->lock);
    return ret;
}

// ---- Port handling / enumeration ----
static int xhci_port_connected(xhci_ctrl_state_t *s, int port) {
    // Clear stale change bits before starting reset so a stale PRC cannot make
    // the reset wait exit immediately.
    uint32_t psc = rd32(s->op, XHCI_OP_PORTSC(port));
    uint32_t neutral = psc & ~(XHCI_PORTSC_PED | XHCI_PORTSC_PR | XHCI_PORTSC_CHANGE_BITS);
    wr32(s->op, XHCI_OP_PORTSC(port), neutral | XHCI_PORTSC_PRC | XHCI_PORTSC_CSC);

    psc = rd32(s->op, XHCI_OP_PORTSC(port));
    neutral = psc & ~(XHCI_PORTSC_PED | XHCI_PORTSC_PR | XHCI_PORTSC_CHANGE_BITS);
    wr32(s->op, XHCI_OP_PORTSC(port), neutral | XHCI_PORTSC_PR);

    timer_timeout_t prst;
    timer_timeout_start(&prst, MS(100));  // 100ms
    int pr_cleared = 0;
    while (!timer_timeout_expired(&prst)) {
        psc = rd32(s->op, XHCI_OP_PORTSC(port));
        // PRC was cleared above, so seeing it set again confirms this reset
        // completed (not a stale bit from an earlier reset).
        if (!(psc & XHCI_PORTSC_PR) && (psc & XHCI_PORTSC_PRC)) {
            pr_cleared = 1;
            break;
        }
    }
    psc = rd32(s->op, XHCI_OP_PORTSC(port));
    neutral = psc & ~(XHCI_PORTSC_PED | XHCI_PORTSC_PR | XHCI_PORTSC_CHANGE_BITS);
    wr32(s->op, XHCI_OP_PORTSC(port), neutral | XHCI_PORTSC_PRC | XHCI_PORTSC_CSC);
    psc = rd32(s->op, XHCI_OP_PORTSC(port));
    if (!pr_cleared || !(psc & XHCI_PORTSC_PED)) {
        DEBUG_PRINT("[xHCI] port not enabled after reset\r\n");
        return -1;
    }
    int xspeed = (psc >> XHCI_PORTSC_SPEED_SHIFT) & XHCI_PORTSC_SPEED_MASK;

    // Submit Enable Slot + Address Device(BSR=1) under s->lock so they don't race
    // with a concurrent transfer. The address-0 phase is serialized via
    // enum_busy and released at SET_ADDRESS or disconnect(0).
    xhci_enum_acquire(s);
    local_spinlock_lock(&s->lock);

    xhci_trb_t out;
    int cc = xhci_command(s, 0, XHCI_TRB_SET_TYPE(TRB_ENABLE_SLOT), &out);
    if (cc != XHCI_CC_SUCCESS) {
        xhci_enum_release(s);
        local_spinlock_unlock(&s->lock);
        DEBUG_PRINT("[xHCI] Enable Slot failed\r\n");
        return -1;
    }
    int slot_id = (out.control >> 24) & 0xFF;
    if (slot_id <= 0 || slot_id > XHCI_MAX_SLOTS) {
        if (slot_id > 0)
            xhci_disable_slot(s, slot_id);
        xhci_enum_release(s);
        local_spinlock_unlock(&s->lock);
        return -1;
    }

    xhci_slot_t *sl = &s->slots[slot_id];
    memset(sl, 0, sizeof(*sl));
    sl->slot_id = slot_id;
    sl->speed = xspeed;
    sl->root_port = port;
    sl->in_use = 1;

    // Device context + DCBAA entry; EP0 ring.
    sl->dev_ctx = alloc_page(&sl->dev_ctx_phys);
    if (sl->dev_ctx == NULL) {
        xhci_release_slot_locked(s, sl, slot_id);
        xhci_enum_release(s);
        local_spinlock_unlock(&s->lock);
        return -1;
    }
    s->dcbaa[slot_id] = sl->dev_ctx_phys;
    if (ring_init(&sl->ep[1].ring) != 0) {
        xhci_release_slot_locked(s, sl, slot_id);
        xhci_enum_release(s);
        local_spinlock_unlock(&s->lock);
        return -1;
    }
    sl->ep[1].configured = 1;

    // Address Device with BSR=1: EP0 usable, device still at address 0.
    if (xhci_address_device(s, sl, 1) != 0) {
        xhci_release_slot_locked(s, sl, slot_id);
        xhci_enum_release(s);
        local_spinlock_unlock(&s->lock);
        DEBUG_PRINT("[xHCI] Address Device (BSR=1) failed\r\n");
        return -1;
    }

    s->enumerating_slot = slot_id;
    local_spinlock_unlock(&s->lock);

    usb_speed_t uspeed = (xspeed == 2) ? usb_speed_low
                         : (xspeed == 3) ? usb_speed_high
                         : (xspeed == 4) ? usb_speed_super
                                         : usb_speed_full;
    DEBUG_PRINT("[xHCI] port up; enumerating\r\n");
    return usb_port_connected(s->handle, port, uspeed);
}

// Free a slot's DMA: the per-endpoint transfer rings and the device context.
static void xhci_free_slot_mem(xhci_slot_t *sl) {
    for (int dci = 1; dci < 32; dci++) {  // DCI 1..31
        if (sl->ep[dci].ring.trbs != NULL)
            xhci_ring_free(&sl->ep[dci].ring);
        sl->ep[dci].configured = 0;
    }
    if (sl->dev_ctx != NULL) {
        physmem_free(sl->dev_ctx_phys, KiB(4));
        sl->dev_ctx = NULL;
        sl->dev_ctx_phys = 0;
    }
}

// CoreUsb disconnect handler: Disable Slot for the device at `dev_addr`, drop its
// DCBAA entry, free its contexts/rings, and release the slot + address mapping.
static void xhci_disconnect(void *hc_state, int dev_addr) {
    xhci_ctrl_state_t *s = (xhci_ctrl_state_t *)hc_state;
    local_spinlock_lock(&s->lock);
    int slot_id = 0;
    if (dev_addr == 0) {
        slot_id = s->enumerating_slot;
        s->enumerating_slot = 0;
        xhci_enum_release(s);
    } else {
        slot_id = s->addr_to_slot[dev_addr & 0xFF];
    }
    if (slot_id > 0 && slot_id <= XHCI_MAX_SLOTS && s->slots[slot_id].in_use) {
        xhci_disable_slot(s, slot_id);
        s->dcbaa[slot_id] = 0;
        xhci_free_slot_mem(&s->slots[slot_id]);
        memset(&s->slots[slot_id], 0, sizeof(s->slots[slot_id]));
        if (s->enumerating_slot == slot_id) {
            s->enumerating_slot = 0;
            xhci_enum_release(s);
        }
        for (int a = 0; a < 256; a++)
            if (s->addr_to_slot[a] == slot_id)
                s->addr_to_slot[a] = 0;
        DEBUG_PRINT("[xHCI] slot disabled for disconnected device\r\n");
    }
    s->addr_to_slot[dev_addr & 0xFF] = 0;
    local_spinlock_unlock(&s->lock);
}

static void xhci_poll_task(xhci_ctrl_state_t *s) {
    while (!s->init_complete) {
        if (s->stop) {
            s->stopped = true;
            task_end_kernel(task_current());
            return;
        }
        task_yield();
    }
    bool seen[256];
    memset(seen, 0, sizeof(seen));
    while (!s->stop) {
        for (int p = 1; p <= s->max_ports; p++) {
            uint32_t psc = rd32(s->op, XHCI_OP_PORTSC(p));
            bool conn = (psc & XHCI_PORTSC_CCS) != 0;
            if (conn && !seen[p]) {
                if (xhci_port_connected(s, p) == 0)
                    seen[p] = true;
            } else if (!conn && seen[p]) {
                seen[p] = false;
                DEBUG_PRINT("[xHCI] port down; disconnecting\r\n");
                usb_port_disconnected(s->handle, p);
            }
        }
        task_yield();
    }
    s->stopped = true;
    task_end_kernel(task_current());
}

int module_init(void *ecam_addr) {
    pci_config_t *device = (pci_config_t *)vmem_phystovirt((intptr_t)ecam_addr, KiB(4), vmem_flags_uncached | vmem_flags_kernel | vmem_flags_rw);
    if (device == NULL)
        return -1;
    device->command.busmaster = 1;
    device->command.mem_space = 1;

    xhci_ctrl_state_t *s = malloc(sizeof(xhci_ctrl_state_t));
    if (s == NULL)
        return -1;
    memset(s, 0, sizeof(*s));
    s->irq_vector = -1;

    usb_hci_desc_t *desc = NULL;
    cs_id task = 0;
    int task_created = 0;
    int task_started = 0;
    int desc_registered = 0;

    uint64_t bar = pci_first_mmio_bar(device);
    s->mmio = (volatile uint8_t *)vmem_phystovirt((intptr_t)bar, KiB(64), vmem_flags_uncached | vmem_flags_kernel | vmem_flags_rw);
    if (s->mmio == NULL)
        goto fail;

    uint8_t caplength = *(volatile uint8_t *)(s->mmio + XHCI_CAP_CAPLENGTH);
    s->op = s->mmio + caplength;
    s->rt = s->mmio + (rd32(s->mmio, XHCI_CAP_RTSOFF) & ~0x1Fu);
    s->db = (volatile uint32_t *)(s->mmio + (rd32(s->mmio, XHCI_CAP_DBOFF) & ~0x3u));

    uint32_t hcs1 = rd32(s->mmio, XHCI_CAP_HCSPARAMS1);
    s->max_slots = hcs1 & 0xFF;
    s->max_ports = (hcs1 >> 24) & 0xFF;
    uint32_t hcc1 = rd32(s->mmio, XHCI_CAP_HCCPARAMS1);
    s->ctx_size = (hcc1 & (1 << 2)) ? 64 : 32;

    // Reset the controller (wall-clock-bounded halt + HCRST waits).
    wr32(s->op, XHCI_OP_USBCMD, 0);
    timer_timeout_t hlt;
    timer_timeout_start(&hlt, MS(100));  // 100ms to halt
    while (!(rd32(s->op, XHCI_OP_USBSTS) & XHCI_USBSTS_HCH))
        if (timer_timeout_expired(&hlt))
            break;
    wr32(s->op, XHCI_OP_USBCMD, XHCI_USBCMD_HCRST);
    timer_timeout_t rst;
    timer_timeout_start(&rst, SEC(1));  // 1s for reset + CNR clear
    while ((rd32(s->op, XHCI_OP_USBCMD) & XHCI_USBCMD_HCRST) || (rd32(s->op, XHCI_OP_USBSTS) & XHCI_USBSTS_CNR))
        if (timer_timeout_expired(&rst))
            break;

    int slots_en = s->max_slots > XHCI_MAX_SLOTS ? XHCI_MAX_SLOTS : s->max_slots;
    wr32(s->op, XHCI_OP_CONFIG, (uint32_t)slots_en);

    // DCBAA.
    s->dcbaa = (uint64_t *)alloc_page(&s->dcbaa_phys);
    if (s->dcbaa == NULL)
        goto fail;
    wr64(s->op, XHCI_OP_DCBAAP, s->dcbaa_phys);

    // Command ring.
    if (ring_init(&s->cmd_ring) != 0)
        goto fail;
    wr64(s->op, XHCI_OP_CRCR, s->cmd_ring.phys | 1 /*RCS*/);

    // Event ring + ERST (single segment).
    uintptr_t er_phys = 0;
    s->event_ring = (xhci_trb_t *)alloc_page(&er_phys);
    if (s->event_ring == NULL)
        goto fail;
    s->event_ring_phys = er_phys;
    s->event_cycle = 1;
    s->event_idx = 0;
    s->erst = alloc_page(&s->erst_phys);
    if (s->erst == NULL)
        goto fail;
    *(uint64_t *)(s->erst + 0) = er_phys;          // ring segment base
    *(uint32_t *)(s->erst + 8) = XHCI_RING_SIZE;   // segment size
    wr32(s->rt, XHCI_RT_IR0 + XHCI_IR_ERSTSZ, 1);
    wr64(s->rt, XHCI_RT_IR0 + XHCI_IR_ERDP, er_phys);
    wr64(s->rt, XHCI_RT_IR0 + XHCI_IR_ERSTBA, s->erst_phys);

    // Bounce buffer for transfers.
    s->bounce_virt = alloc_page(&s->bounce_phys);
    if (s->bounce_virt == NULL)
        goto fail;

    // MSI: allocate a vector and register the ISR before enabling the device's
    // MSI capability. Fail cleanly if no MSI capability/vector is available.
    int msi_vector = pci_setup_msi_handler(device, interrupt_flags_exclusive, xhci_isr);
    if (msi_vector < 0) {
        DEBUG_PRINT("[xHCI] MSI setup failed\r\n");
        goto fail;
    }
    s->irq_vector = msi_vector;

    // Enable interrupter 0 (IMAN.IE); moderate to avoid an event-interrupt storm.
    wr32(s->rt, XHCI_RT_IR0 + XHCI_IR_IMOD, 4000);  // ~1ms interval
    wr32(s->rt, XHCI_RT_IR0 + XHCI_IR_IMAN, XHCI_IMAN_IE);

    // Run, with controller-level interrupt enable (USBCMD.INTE).
    wr32(s->op, XHCI_OP_USBCMD, XHCI_USBCMD_RS | XHCI_USBCMD_INTE);

    desc = malloc(sizeof(usb_hci_desc_t));
    if (desc == NULL)
        goto fail;
    memset(desc, 0, sizeof(*desc));
    strncpy(desc->name, "xhci", 16);
    desc->state = s;
    desc->device_type = usb_device_type_xhci;
    desc->handlers.control = xhci_control;
    desc->handlers.interrupt_in = xhci_interrupt_in;
    desc->handlers.bulk = xhci_bulk;
    desc->handlers.prepare_downstream = xhci_prepare_downstream;
    desc->handlers.mark_hub = xhci_mark_hub;
    desc->handlers.disconnect = xhci_disconnect;

    if (task_create_kernel("xhci_poll", task_permissions_kernel, &task) != CS_OK)
        goto fail;
    task_created = 1;
    if (task_start_kernel(task, (void (*)(void *))xhci_poll_task, s) != CS_OK) {
        task_end_kernel(task);
        task_created = 0;
        goto fail;
    }
    task_started = 1;

    if (usb_register_hostcontroller(desc, &s->handle) != 0)
        goto fail;
    desc_registered = 1;

    // Link only after op/rt/irq_vector and all DMA are initialized so the ISR
    // never sees a partially-initialized instance.
    int cli_state = cli();
    local_spinlock_lock(&instance_lock);
    s->next = instances;
    instances = s;
    local_spinlock_unlock(&instance_lock);
    sti(cli_state);

    // Power all ports.
    for (int p = 1; p <= s->max_ports; p++) {
        uint32_t psc = rd32(s->op, XHCI_OP_PORTSC(p));
        wr32(s->op, XHCI_OP_PORTSC(p), psc | XHCI_PORTSC_PP);
    }
    timer_busywait_ns(MS(100));  // 100ms port power-good settle (USB 2.0 bPwrOn2PwrGood worst case)

    s->init_complete = true;
    DEBUG_PRINT("[xHCI] init complete\r\n");
    return 0;

fail:
    if (task_started) {
        s->stop = true;
        s->init_complete = true;
        while (!s->stopped)
            task_yield();
    } else if (task_created) {
        task_end_kernel(task);
    }
    if (s->op != NULL) {
        wr32(s->op, XHCI_OP_USBCMD, 0);
        if (s->rt != NULL)
            wr32(s->rt, XHCI_RT_IR0 + XHCI_IR_IMAN, 0);
        timer_timeout_t ft;
        timer_timeout_start(&ft, MS(100));
        while (!(rd32(s->op, XHCI_OP_USBSTS) & XHCI_USBSTS_HCH))
            if (timer_timeout_expired(&ft))
                break;
    }
    if (desc != NULL && !desc_registered)
        free(desc);
    if (s->cmd_ring.trbs != NULL)
        xhci_ring_free(&s->cmd_ring);
    if (s->event_ring != NULL)
        physmem_free(s->event_ring_phys, KiB(4));
    if (s->erst != NULL)
        physmem_free(s->erst_phys, KiB(4));
    if (s->bounce_virt != NULL)
        physmem_free(s->bounce_phys, KiB(4));
    if (s->dcbaa != NULL)
        physmem_free(s->dcbaa_phys, KiB(4));
    free(s);
    return -1;
}
