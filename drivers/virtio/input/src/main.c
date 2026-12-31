// Copyright (c) 2026 Himanshu Goel
//
// This software is released under the MIT License.
// https://opensource.org/licenses/MIT
//
// virtio-input driver (PCI 1af4:1052), ported from the June Lisp prototype in
// cardinal-semi/lisp/drivers/virtio-input.clp.
//
// QEMU exposes virtio-keyboard-pci, virtio-mouse-pci and virtio-tablet-pci all
// under the same PCI ID. The device kind is determined from its config-space
// EV_BITS bitmap: EV_ABS => tablet, EV_REL with REL_X/REL_Y => mouse, EV_KEY
// with keyboard keycodes => keyboard. One driver module instance feeds one
// CoreInput keyboard and/or pointer device.
//
// Up to four independent virtio-input devices are supported in one loaded
// module copy. Each device gets its own state (queues, device config, poll
// state and task argument) so keyboard and tablet can be initialized back to
// back without clobbering each other.
//
// eventq (queue 0) is filled with 32 device-writable 8-byte
// virtio_input_event buffers. On each used-ring completion the event is fed
// through the reducer and the descriptor is re-posted. EV_KEY keyboard events
// are emitted immediately; pointer motion/button state is accumulated and
// flushed on EV_SYN (matching the Lisp reducer). statusq (queue 1) is set up
// and left idle.
//
// CoreInput's input_device_event_t stores pointer position as a float in a
// union. This module has no FP arithmetic: like drivers/ps2/src/ps2.c it only
// performs the scalar integer->float assignment into .position (the target is
// built with -mno-sse; clang lowers this without SSE instructions).

#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <types.h>

#include <cardinal/local_spinlock.h>

#include "virtio.h"
#include "virtio_input.h"

#include "SysVirtualMemory/vmem.h"
#include "SysPhysicalMemory/phys_mem.h"
#include "SysTaskMgr/task.h"

#include "CoreInput/input.h"

#define VIRTIO_INPUT_EVQ_SIZE 64
#define VIRTIO_INPUT_MAX_DEVICES 4

typedef struct
{
    input_device_event_t evq[VIRTIO_INPUT_EVQ_SIZE];
    int head;
    int tail;
    int lock;
} virtio_input_queue_t;

typedef struct PACKED
{
    uint32_t id;
    uint32_t len;
} virtio_input_used_elem_t;

typedef struct
{
    bool in_use;
    int slot;

    virtio_state_t *common_state;
    volatile uint8_t *dev_cfg;

    // Per-instance arrays handed to virtio_initialize().
    virtio_virtq_cmd_state_t *qstate[2];
    int avail_idx[2];
    int used_idx[2];

    volatile virtq_desc_t *descs;
    volatile virtq_avail_t *avail;
    volatile virtq_used_t *used;
    uint16_t qlen;
    uint16_t last_used;
    int nev;

    uint8_t *evbuf;
    uintptr_t evbuf_phys;

    bool has_keyboard;
    bool has_pointer;
    bool has_abs;

    virtio_input_pointer_state_t ptr;

    virtio_input_queue_t kbd_q;
    virtio_input_queue_t ptr_q;

    input_device_desc_t kbd_desc;
    input_device_desc_t ptr_desc;
    bool kbd_registered;
    bool ptr_registered;

    virtio_poll_state_t poll;
} virtio_input_driver_state_t;

static virtio_input_driver_state_t devices[VIRTIO_INPUT_MAX_DEVICES];

// Linux evdev keycode -> CoreInput kbd_keys_t. Covers the keys a QEMU
// virtio-keyboard emits; unknown codes fall back to kbd_keys_unkn.
static uint32_t virtio_input_key_to_kbd(uint16_t code)
{
    static const uint32_t keymap[128] = {
        [0x01] = kbd_keys_esc,
        [0x02] = kbd_keys_1,
        [0x03] = kbd_keys_2,
        [0x04] = kbd_keys_3,
        [0x05] = kbd_keys_4,
        [0x06] = kbd_keys_5,
        [0x07] = kbd_keys_6,
        [0x08] = kbd_keys_7,
        [0x09] = kbd_keys_8,
        [0x0a] = kbd_keys_9,
        [0x0b] = kbd_keys_0,
        [0x0c] = kbd_keys_sub,
        [0x0d] = kbd_keys_eq,
        [0x0e] = kbd_keys_bksp,
        [0x0f] = kbd_keys_tab,
        [0x10] = kbd_keys_Q,
        [0x11] = kbd_keys_W,
        [0x12] = kbd_keys_E,
        [0x13] = kbd_keys_R,
        [0x14] = kbd_keys_T,
        [0x15] = kbd_keys_Y,
        [0x16] = kbd_keys_U,
        [0x17] = kbd_keys_I,
        [0x18] = kbd_keys_O,
        [0x19] = kbd_keys_P,
        [0x1a] = kbd_keys_lsqbrac,
        [0x1b] = kbd_keys_rsqbrac,
        [0x1c] = kbd_keys_enter,
        [0x1d] = kbd_keys_lctrl,
        [0x1e] = kbd_keys_A,
        [0x1f] = kbd_keys_S,
        [0x20] = kbd_keys_D,
        [0x21] = kbd_keys_F,
        [0x22] = kbd_keys_G,
        [0x23] = kbd_keys_H,
        [0x24] = kbd_keys_J,
        [0x25] = kbd_keys_K,
        [0x26] = kbd_keys_L,
        [0x27] = kbd_keys_semicolon,
        [0x28] = kbd_keys_apostrophe,
        [0x29] = kbd_keys_tick,
        [0x2a] = kbd_keys_lshft,
        [0x2b] = kbd_keys_bckslash,
        [0x2c] = kbd_keys_Z,
        [0x2d] = kbd_keys_X,
        [0x2e] = kbd_keys_C,
        [0x2f] = kbd_keys_V,
        [0x30] = kbd_keys_B,
        [0x31] = kbd_keys_N,
        [0x32] = kbd_keys_M,
        [0x33] = kbd_keys_comma,
        [0x34] = kbd_keys_period,
        [0x35] = kbd_keys_fwdslash,
        [0x36] = kbd_keys_rshft,
        [0x37] = kbd_keys_kp_mul,
        [0x38] = kbd_keys_lalt,
        [0x39] = kbd_keys_space,
        [0x3a] = kbd_keys_caps,
        [0x3b] = kbd_keys_f1,
        [0x3c] = kbd_keys_f2,
        [0x3d] = kbd_keys_f3,
        [0x3e] = kbd_keys_f4,
        [0x3f] = kbd_keys_f5,
        [0x40] = kbd_keys_f6,
        [0x41] = kbd_keys_f7,
        [0x42] = kbd_keys_f8,
        [0x43] = kbd_keys_f9,
        [0x44] = kbd_keys_f10,
        [0x45] = kbd_keys_num,
        [0x46] = kbd_keys_scroll,
        [0x47] = kbd_keys_kp_7,
        [0x48] = kbd_keys_kp_8,
        [0x49] = kbd_keys_kp_9,
        [0x4a] = kbd_keys_kp_sub,
        [0x4b] = kbd_keys_kp_4,
        [0x4c] = kbd_keys_kp_5,
        [0x4d] = kbd_keys_kp_6,
        [0x4e] = kbd_keys_kp_add,
        [0x4f] = kbd_keys_kp_1,
        [0x50] = kbd_keys_kp_2,
        [0x51] = kbd_keys_kp_3,
        [0x52] = kbd_keys_kp_0,
        [0x53] = kbd_keys_kp_dot,
        [0x57] = kbd_keys_f11,
        [0x58] = kbd_keys_f12,
        [0x60] = kbd_keys_kp_en,
        [0x61] = kbd_keys_rctrl,
        [0x62] = kbd_keys_kp_div,
        [0x63] = kbd_keys_prntscrn,
        [0x64] = kbd_keys_ralt,
        [0x66] = kbd_keys_home,
        [0x67] = kbd_keys_up,
        [0x68] = kbd_keys_pgup,
        [0x69] = kbd_keys_left,
        [0x6a] = kbd_keys_right,
        [0x6b] = kbd_keys_end,
        [0x6c] = kbd_keys_down,
        [0x6d] = kbd_keys_pgdn,
        [0x6e] = kbd_keys_insert,
        [0x6f] = kbd_keys_del,
        [0x77] = kbd_keys_pause,
        [0x7d] = kbd_keys_lwin,
        [0x7e] = kbd_keys_rwin,
        [0x7f] = kbd_keys_apps,
    };

    if (code < 128)
        return keymap[code];
    return (uint32_t)kbd_keys_unkn;
}

static void virtio_input_queue_push(virtio_input_queue_t *q, const input_device_event_t *ev)
{
    local_spinlock_lock(&q->lock);
    int next = (q->head + 1) % VIRTIO_INPUT_EVQ_SIZE;
    if (next != q->tail) // drop if full
    {
        q->evq[q->head] = *ev;
        q->head = next;
    }
    local_spinlock_unlock(&q->lock);
}

static bool virtio_input_has_pending(void *state)
{
    virtio_input_queue_t *q = (virtio_input_queue_t *)state;
    if (q == NULL)
        return false;

    local_spinlock_lock(&q->lock);
    bool pending = q->head != q->tail;
    local_spinlock_unlock(&q->lock);
    return pending;
}

static void virtio_input_read_event(void *state, input_device_event_t *out)
{
    virtio_input_queue_t *q = (virtio_input_queue_t *)state;
    if (out == NULL)
        return;

    if (q == NULL)
    {
        memset(out, 0, sizeof(*out));
        return;
    }

    local_spinlock_lock(&q->lock);
    if (q->head != q->tail)
    {
        *out = q->evq[q->tail];
        q->tail = (q->tail + 1) % VIRTIO_INPUT_EVQ_SIZE;
    }
    else
    {
        memset(out, 0, sizeof(*out));
    }
    local_spinlock_unlock(&q->lock);
}

static void virtio_input_push_key(virtio_input_driver_state_t *d, uint32_t index, bool down)
{
    input_device_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.timestamp = 0;
    ev.is_btn_event = true;
    ev.index = index;
    ev.state = down;
    virtio_input_queue_push(&d->kbd_q, &ev);
}

static void virtio_input_push_button(virtio_input_driver_state_t *d, uint32_t index, bool down)
{
    input_device_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.timestamp = 0;
    ev.is_btn_event = true;
    ev.index = index;
    ev.state = down;
    virtio_input_queue_push(&d->ptr_q, &ev);
}

static void virtio_input_push_axis(virtio_input_driver_state_t *d, uint32_t index, int32_t value)
{
    input_device_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.timestamp = 0;
    ev.is_btn_event = false;
    ev.index = index;
    // Scalar integer->float assignment into the union member, exactly like
    // drivers/ps2/src/ps2.c. No FP arithmetic is performed here.
    ev.position = (int)value;
    virtio_input_queue_push(&d->ptr_q, &ev);
}

static void virtio_input_flush_pointer(virtio_input_driver_state_t *d)
{
    virtio_input_pointer_state_t *p = &d->ptr;

    if (d->has_pointer)
    {
        if (p->dirty_x)
            virtio_input_push_axis(d, VIRTIO_INPUT_AXIS_X, p->x);
        if (p->dirty_y)
            virtio_input_push_axis(d, VIRTIO_INPUT_AXIS_Y, p->y);
        if (p->dirty_wheel)
            virtio_input_push_axis(d, VIRTIO_INPUT_AXIS_WHEEL, p->wheel);
        if (p->dirty_btn)
            virtio_input_push_button(d, VIRTIO_INPUT_BTN_LEFT_INDEX, p->down);
    }

    // Relative motion deltas are per-report accumulations, not an absolute
    // position; reset them after flushing so they do not grow forever. Tablets
    // (has_abs) keep their absolute position. Wheel is always a delta.
    if (!d->has_abs)
    {
        p->x = 0;
        p->y = 0;
    }
    p->wheel = 0;

    p->dirty_x = false;
    p->dirty_y = false;
    p->dirty_wheel = false;
    p->dirty_btn = false;
}

static void virtio_input_handle_event(virtio_input_driver_state_t *d, const virtio_input_event_t *ev)
{
    virtio_input_pointer_state_t *p = &d->ptr;
    int32_t value = (int32_t)ev->value;

    switch (ev->type)
    {
    case VIRTIO_INPUT_EV_ABS:
        if (!d->has_pointer)
            break;
        if (ev->code == VIRTIO_INPUT_ABS_X)
        {
            p->x = value;
            p->dirty_x = true;
        }
        else if (ev->code == VIRTIO_INPUT_ABS_Y)
        {
            p->y = value;
            p->dirty_y = true;
        }
        break;

    case VIRTIO_INPUT_EV_REL:
        if (!d->has_pointer)
            break;
        if (ev->code == VIRTIO_INPUT_REL_X)
        {
            p->x += value;
            p->dirty_x = true;
        }
        else if (ev->code == VIRTIO_INPUT_REL_Y)
        {
            p->y += value;
            p->dirty_y = true;
        }
        else if (ev->code == VIRTIO_INPUT_REL_WHEEL)
        {
            p->wheel += value;
            p->dirty_wheel = true;
        }
        break;

    case VIRTIO_INPUT_EV_KEY:
        if (ev->code == VIRTIO_INPUT_BTN_LEFT)
        {
            if (!d->has_pointer)
                break;
            if (value == 1)
            {
                p->down = true;
                p->dirty_btn = true;
            }
            else if (value == 0)
            {
                p->down = false;
                p->dirty_btn = true;
            }
            // value 2 is autorepeat for a button: no state change.
        }
        else if (d->has_keyboard)
        {
            if (value == 0 || value == 1 || value == 2)
            {
                uint32_t key = virtio_input_key_to_kbd(ev->code);
                virtio_input_push_key(d, key, value != 0);
            }
        }
        // Right/middle buttons and REL_HWHEEL are not handled: CoreInput's
        // input.h defines no corresponding pointer event indices.
        break;

    case VIRTIO_INPUT_EV_SYN:
        virtio_input_flush_pointer(d);
        break;

    default:
        break;
    }
}

// Device-specific config access. QEMU's virtio-input config window has
// select at offset 0, subsel at offset 1, size at offset 2 and the selected
// data at offset 8. Each access is an MMIO transaction to QEMU, so write the
// select/subsel pair as one 16-bit store and fence before reading size/data.
static void virtio_input_cfg_select(volatile uint8_t *cfg, uint8_t select, uint8_t subsel)
{
    uint16_t sel = (uint16_t)select | ((uint16_t)subsel << 8);
    __sync_synchronize();
    *(volatile uint16_t *)(uintptr_t)cfg = sel;
    __sync_synchronize();
}

static bool virtio_input_cfg_has_ev(volatile uint8_t *cfg, uint8_t evtype)
{
    virtio_input_cfg_select(cfg, VIRTIO_INPUT_CFG_EV_BITS, evtype);
    return cfg[VIRTIO_INPUT_CFG_SIZE] != 0;
}

static bool virtio_input_cfg_has_bit(volatile uint8_t *cfg, uint8_t evtype, uint16_t code)
{
    virtio_input_cfg_select(cfg, VIRTIO_INPUT_CFG_EV_BITS, evtype);

    uint8_t size = cfg[VIRTIO_INPUT_CFG_SIZE];
    uint32_t byte = (uint32_t)code / 8u;
    if (byte >= (uint32_t)size)
        return false;

    uint8_t bit = (uint8_t)(1u << (code % 8u));
    return (cfg[VIRTIO_INPUT_CFG_DATA + byte] & bit) != 0;
}

static bool virtio_input_cfg_has_keybit(volatile uint8_t *cfg, uint16_t code)
{
    return virtio_input_cfg_has_bit(cfg, VIRTIO_INPUT_EV_KEY, code);
}

static uint32_t virtio_input_cfg_read_u32(volatile uint8_t *cfg, int off)
{
    uint32_t v = 0;
    for (int i = 0; i < 4; i++)
        v |= ((uint32_t)cfg[off + i]) << (8 * i);
    return v;
}

static void virtio_input_cfg_read_name(volatile uint8_t *cfg, char *out, size_t cap)
{
    if (out == NULL || cap == 0)
        return;

    out[0] = '\0';
    virtio_input_cfg_select(cfg, VIRTIO_INPUT_CFG_ID_NAME, 0);

    uint8_t size = cfg[VIRTIO_INPUT_CFG_SIZE];
    size_t n = (size_t)size;
    if (n >= cap)
        n = cap - 1;
    for (size_t i = 0; i < n; i++)
        out[i] = (char)cfg[VIRTIO_INPUT_CFG_DATA + i];
    out[n] = '\0';
}

static bool virtio_input_name_has(const char *name, const char *needle)
{
    if (name == NULL || needle == NULL)
        return false;

    for (size_t i = 0; name[i] != '\0'; i++)
    {
        size_t j = 0;
        while (needle[j] != '\0')
        {
            char a = name[i + j];
            if (a == '\0')
                break;
            if (a >= 'A' && a <= 'Z')
                a = (char)(a - 'A' + 'a');
            char b = needle[j];
            if (b >= 'A' && b <= 'Z')
                b = (char)(b - 'A' + 'a');
            if (a != b)
                break;
            j++;
        }
        if (needle[j] == '\0')
            return true;
    }
    return false;
}

static bool virtio_input_cfg_abs_info(volatile uint8_t *cfg, uint8_t axis, int32_t *min, int32_t *max)
{
    virtio_input_cfg_select(cfg, VIRTIO_INPUT_CFG_ABS_INFO, axis);

    if (cfg[VIRTIO_INPUT_CFG_SIZE] == 0)
        return false;

    *min = (int32_t)virtio_input_cfg_read_u32(cfg, VIRTIO_INPUT_CFG_DATA);
    *max = (int32_t)virtio_input_cfg_read_u32(cfg, VIRTIO_INPUT_CFG_DATA + 4);
    return true;
}

static void virtio_input_post_events(virtio_input_driver_state_t *d)
{
    int n = VIRTIO_INPUT_NEV;
    if (n > (int)d->qlen)
        n = (int)d->qlen;

    volatile uint16_t *aring = (volatile uint16_t *)((volatile uint8_t *)d->avail + 4);

    for (int i = 0; i < n; i++)
    {
        d->descs[i].addr = (uint64_t)(d->evbuf_phys + (uintptr_t)i * VIRTIO_INPUT_EVENT_SIZE);
        d->descs[i].len = VIRTIO_INPUT_EVENT_SIZE;
        d->descs[i].flags = VIRTQ_DESC_F_WRITE;
        d->descs[i].next = 0;
        aring[i] = (uint16_t)i;
    }

    d->nev = n;
    __sync_synchronize();
    d->avail->idx = (uint16_t)n;
    __sync_synchronize();
    virtio_notify(d->common_state, VIRTIO_INPUT_Q_EVENT);
}

static void virtio_input_poll(virtio_input_driver_state_t *d)
{
    volatile virtio_input_used_elem_t *uring =
        (volatile virtio_input_used_elem_t *)((volatile uint8_t *)d->used + 4);
    volatile uint16_t *aring =
        (volatile uint16_t *)((volatile uint8_t *)d->avail + 4);

    uint16_t used_idx = d->used->idx;
    bool recycled = false;

    while (d->last_used != used_idx)
    {
        uint16_t slot = (uint16_t)(d->last_used % d->qlen);
        uint32_t id = uring[slot].id;
        uint32_t len = uring[slot].len;
        d->last_used++;

        if (id < (uint32_t)d->nev)
        {
            if (len >= VIRTIO_INPUT_EVENT_SIZE)
            {
                __sync_synchronize();
                virtio_input_event_t ev;
                memcpy(&ev, d->evbuf + (size_t)id * VIRTIO_INPUT_EVENT_SIZE, sizeof(ev));
                virtio_input_handle_event(d, &ev);
            }

            uint16_t aidx = d->avail->idx;
            aring[aidx % d->qlen] = (uint16_t)id;
            __sync_synchronize();
            d->avail->idx = (uint16_t)(aidx + 1);
            recycled = true;
        }

        used_idx = d->used->idx;
    }

    if (recycled)
    {
        __sync_synchronize();
        virtio_notify(d->common_state, VIRTIO_INPUT_Q_EVENT);
    }

    if (d->common_state->isr_cfg != NULL)
    {
        volatile uint32_t isr = *d->common_state->isr_cfg;
        (void)isr;
    }
}

static void virtio_input_ack_and_signal(int slot)
{
    virtio_input_driver_state_t *d = &devices[slot];
    if (d->common_state != NULL && d->common_state->isr_cfg != NULL)
        (void)*d->common_state->isr_cfg;
    virtio_poll_signal(&d->poll);
}

static void virtio_input_intrpt_handler0(int idx)
{
    (void)idx;
    virtio_input_ack_and_signal(0);
}

static void virtio_input_intrpt_handler1(int idx)
{
    (void)idx;
    virtio_input_ack_and_signal(1);
}

static void virtio_input_intrpt_handler2(int idx)
{
    (void)idx;
    virtio_input_ack_and_signal(2);
}

static void virtio_input_intrpt_handler3(int idx)
{
    (void)idx;
    virtio_input_ack_and_signal(3);
}

static void virtio_input_poll_cb(void *ctx)
{
    virtio_input_driver_state_t *d = (virtio_input_driver_state_t *)ctx;
    if (d != NULL)
        virtio_input_poll(d);
}

static void virtio_input_task_handler(void *arg)
{
    virtio_input_driver_state_t *d = (virtio_input_driver_state_t *)arg;
    if (d == NULL)
        return;

    // poll_always provides a missed-MSI fallback; the shared loop sleeps when
    // the poll pass was not triggered by a real interrupt.
    virtio_run_poll_loop(&d->poll, virtio_input_poll_cb, d);
}

static void virtio_input_log_hex(const char *label, uint32_t value)
{
    char buf[12];
    DEBUG_PRINT("[VirtioInput] ");
    DEBUG_PRINT(label);
    DEBUG_PRINT("0x");
    DEBUG_PRINT(itoa((int)value, buf, 16));
    DEBUG_PRINT("\r\n");
}

int module_init(void *ecam_addr)
{
    if (ecam_addr == NULL)
    {
        DEBUG_PRINT("[VirtioInput] no device present\r\n");
        return 0;
    }

    int slot = -1;
    for (int i = 0; i < VIRTIO_INPUT_MAX_DEVICES; i++)
    {
        if (!devices[i].in_use)
        {
            slot = i;
            break;
        }
    }
    if (slot < 0)
    {
        DEBUG_PRINT("[VirtioInput] too many devices\r\n");
        return 0;
    }

    virtio_input_driver_state_t *d = &devices[slot];
    memset(d, 0, sizeof(*d));
    d->in_use = true;
    d->slot = slot;

    DEBUG_PRINT("[VirtioInput] initializing...\r\n");

    void (*intr)(int) = virtio_input_intrpt_handler0;
    switch (slot)
    {
    case 0:
        intr = virtio_input_intrpt_handler0;
        break;
    case 1:
        intr = virtio_input_intrpt_handler1;
        break;
    case 2:
        intr = virtio_input_intrpt_handler2;
        break;
    case 3:
        intr = virtio_input_intrpt_handler3;
        break;
    default:
        break;
    }

    d->common_state = virtio_initialize(ecam_addr, intr, d->qstate, d->avail_idx, d->used_idx);
    if (d->common_state == NULL)
    {
        DEBUG_PRINT("[VirtioInput] virtio_initialize failed\r\n");
        goto fail;
    }

    uint32_t feat_lo = virtio_getfeatures(d->common_state, 0);
    uint32_t feat_hi = virtio_getfeatures(d->common_state, 1);

    virtio_input_log_hex("features low=", feat_lo);
    virtio_input_log_hex("features high=", feat_hi);

    if ((feat_hi & 1u) == 0)
    {
        DEBUG_PRINT("[VirtioInput] VIRTIO_F_VERSION_1 not offered, exiting\r\n");
        goto fail;
    }

    // Only VERSION_1 is wanted; no optional low-order features.
    virtio_setfeatures(d->common_state, 1, 1);
    virtio_setfeatures(d->common_state, 0, 0);

    if (!virtio_features_ok(d->common_state))
    {
        DEBUG_PRINT("[VirtioInput] device rejected FEATURES_OK\r\n");
        goto fail;
    }

    if (d->common_state->dev_cfg == NULL)
    {
        DEBUG_PRINT("[VirtioInput] missing device config capability\r\n");
        goto fail;
    }
    d->dev_cfg = (volatile uint8_t *)d->common_state->dev_cfg;

    bool has_abs = virtio_input_cfg_has_ev(d->dev_cfg, VIRTIO_INPUT_EV_ABS);
    bool has_rel = virtio_input_cfg_has_bit(d->dev_cfg, VIRTIO_INPUT_EV_REL, VIRTIO_INPUT_REL_X) ||
                   virtio_input_cfg_has_bit(d->dev_cfg, VIRTIO_INPUT_EV_REL, VIRTIO_INPUT_REL_Y);
    bool has_key = virtio_input_cfg_has_ev(d->dev_cfg, VIRTIO_INPUT_EV_KEY);
    bool has_btn_left = virtio_input_cfg_has_keybit(d->dev_cfg, VIRTIO_INPUT_BTN_LEFT);
    bool has_kbd_keys = virtio_input_cfg_has_keybit(d->dev_cfg, VIRTIO_INPUT_KEY_A) ||
                        virtio_input_cfg_has_keybit(d->dev_cfg, VIRTIO_INPUT_KEY_ESC);

    char dev_name[64];
    virtio_input_cfg_read_name(d->dev_cfg, dev_name, sizeof(dev_name));

    // Fallback to the ID_NAME string only if the EV_BITS probe saw nothing.
    if (!has_abs && !has_rel)
    {
        if (virtio_input_name_has(dev_name, "tablet"))
            has_abs = true;
        else if (virtio_input_name_has(dev_name, "mouse"))
            has_rel = true;
    }
    if (!has_kbd_keys && !has_btn_left && virtio_input_name_has(dev_name, "keyboard"))
        has_kbd_keys = true;

    d->has_abs = has_abs;
    d->has_pointer = has_abs || has_rel || has_btn_left;
    d->has_keyboard = has_kbd_keys || (has_key && !d->has_pointer);
    if (!d->has_keyboard && !d->has_pointer)
        d->has_keyboard = true; // default like the Lisp driver

    const char *kind = "keyboard";
    if (d->has_keyboard && d->has_pointer)
        kind = "keyboard+pointer";
    else if (has_abs)
        kind = "tablet";
    else if (has_rel)
        kind = "mouse";

    DEBUG_PRINT("[VirtioInput] device type=");
    DEBUG_PRINT(kind);
    DEBUG_PRINT(d->has_abs ? " (absolute)" : " (relative)");
    DEBUG_PRINT(" name=");
    DEBUG_PRINT(dev_name);
    DEBUG_PRINT("\r\n");

    // Seed a tablet's pointer at the ABS range midpoint; a relative mouse
    // starts at the origin.
    if (has_abs)
    {
        int32_t min_x = 0, max_x = 0, min_y = 0, max_y = 0;
        if (virtio_input_cfg_abs_info(d->dev_cfg, VIRTIO_INPUT_ABS_X, &min_x, &max_x))
            d->ptr.x = (int32_t)(((int64_t)min_x + (int64_t)max_x) / 2);
        if (virtio_input_cfg_abs_info(d->dev_cfg, VIRTIO_INPUT_ABS_Y, &min_y, &max_y))
            d->ptr.y = (int32_t)(((int64_t)min_y + (int64_t)max_y) / 2);
    }

    void *eventq = virtio_setupqueue(d->common_state, VIRTIO_INPUT_Q_EVENT, VIRTIO_INPUT_QUEUE_LEN);
    if (eventq == NULL)
    {
        DEBUG_PRINT("[VirtioInput] eventq setup failed\r\n");
        goto fail;
    }

    // Use the queue length the device actually accepted (clamped/rounded by
    // virtio_setupqueue) for the ring layout and descriptor count.
    d->common_state->common_cfg->queue_select = VIRTIO_INPUT_Q_EVENT;
    uint16_t event_qlen = d->common_state->common_cfg->queue_size;
    if (event_qlen == 0)
    {
        DEBUG_PRINT("[VirtioInput] invalid eventq size\r\n");
        goto fail;
    }
    d->qlen = event_qlen;

    void *statusq = virtio_setupqueue(d->common_state, VIRTIO_INPUT_Q_STATUS, VIRTIO_INPUT_QUEUE_LEN);
    if (statusq == NULL)
    {
        DEBUG_PRINT("[VirtioInput] statusq setup failed\r\n");
        goto fail;
    }

    virtio_driver_ok(d->common_state);

    d->nev = VIRTIO_INPUT_NEV;
    if (d->nev > (int)d->qlen)
        d->nev = (int)d->qlen;
    size_t evbuf_sz = (size_t)d->nev * VIRTIO_INPUT_EVENT_SIZE;
    uintptr_t evbuf_phys = physmem_alloc(0, 0, physmem_alloc_flags_data, evbuf_sz);
    if (evbuf_phys == PHYSMEM_NO_ALLOC)
    {
        DEBUG_PRINT("[VirtioInput] out of memory allocating event buffers\r\n");
        goto fail;
    }
    d->evbuf_phys = evbuf_phys;
    d->evbuf = (uint8_t *)vmem_phystovirt((intptr_t)evbuf_phys, evbuf_sz,
                                          vmem_flags_uncached | vmem_flags_kernel | vmem_flags_rw);
    memset(d->evbuf, 0, evbuf_sz);

    uint8_t *qbase = (uint8_t *)eventq;
    d->descs = (volatile virtq_desc_t *)qbase;
    d->avail = (volatile virtq_avail_t *)(qbase +
                                          virtio_queue_avail_offset(d->qlen));
    d->used = (volatile virtq_used_t *)(qbase +
                                        virtio_queue_used_offset(d->qlen));
    d->last_used = 0;

    if (d->has_keyboard)
    {
        d->kbd_desc.handlers.has_pending = virtio_input_has_pending;
        d->kbd_desc.handlers.read = virtio_input_read_event;
        d->kbd_desc.type = input_device_type_keyboard;
        d->kbd_desc.features = input_device_features_none;
        d->kbd_desc.state = &d->kbd_q;
        strncpy(d->kbd_desc.name, "Virtio Keyboard", sizeof(d->kbd_desc.name) - 1);
        if (input_device_register(&d->kbd_desc) == 0)
        {
            d->kbd_registered = true;
            DEBUG_PRINT("[VirtioInput] registered keyboard with CoreInput\r\n");
        }
        else
        {
            DEBUG_PRINT("[VirtioInput] keyboard registration failed\r\n");
        }
    }

    if (d->has_pointer)
    {
        d->ptr_desc.handlers.has_pending = virtio_input_has_pending;
        d->ptr_desc.handlers.read = virtio_input_read_event;
        d->ptr_desc.type = input_device_type_mouse;
        d->ptr_desc.features = has_abs ? input_device_features_absolutepos
                                       : input_device_features_none;
        d->ptr_desc.state = &d->ptr_q;
        strncpy(d->ptr_desc.name,
                has_abs ? "Virtio Tablet" : "Virtio Mouse",
                sizeof(d->ptr_desc.name) - 1);
        if (input_device_register(&d->ptr_desc) == 0)
        {
            d->ptr_registered = true;
            DEBUG_PRINT("[VirtioInput] registered pointer with CoreInput\r\n");
        }
        else
        {
            DEBUG_PRINT("[VirtioInput] pointer registration failed\r\n");
        }
    }

    if (!d->kbd_registered && !d->ptr_registered)
    {
        DEBUG_PRINT("[VirtioInput] no CoreInput device registered\r\n");
        goto fail;
    }

    virtio_input_post_events(d);

    static const char *const task_names[VIRTIO_INPUT_MAX_DEVICES] = {
        "virtio_input_0",
        "virtio_input_1",
        "virtio_input_2",
        "virtio_input_3",
    };

    cs_id task_id = 0;
    if (task_create_kernel(task_names[slot], task_permissions_kernel, &task_id) != CS_OK)
    {
        DEBUG_PRINT("[VirtioInput] task_create_kernel failed\r\n");
        goto fail;
    }

    virtio_poll_set_poll_always(&d->poll, 1);
    virtio_poll_set_inited(&d->poll, 1);
    if (task_start_kernel(task_id, virtio_input_task_handler, d) != CS_OK)
    {
        DEBUG_PRINT("[VirtioInput] task_start_kernel failed\r\n");
        task_end_kernel(task_id);
        goto fail;
    }

    DEBUG_PRINT("[VirtioInput] up\r\n");
    return 0;

fail:
    if (d->kbd_registered)
    {
        input_device_unregister(&d->kbd_desc);
        d->kbd_registered = false;
    }
    if (d->ptr_registered)
    {
        input_device_unregister(&d->ptr_desc);
        d->ptr_registered = false;
    }
    if (d->evbuf_phys != 0)
    {
        physmem_free(d->evbuf_phys, (size_t)d->nev * VIRTIO_INPUT_EVENT_SIZE);
        d->evbuf_phys = 0;
        d->evbuf = NULL;
    }
    if (d->common_state != NULL)
    {
        virtio_shutdown(d->common_state);
        d->common_state = NULL;
    }
    virtio_poll_set_inited(&d->poll, 0);
    virtio_poll_set_poll_always(&d->poll, 0);
    d->in_use = false;
    return 0;
}
