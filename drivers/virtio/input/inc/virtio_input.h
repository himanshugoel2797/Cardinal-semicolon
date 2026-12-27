// Copyright (c) 2026 Himanshu Goel
//
// This software is released under the MIT License.
// https://opensource.org/licenses/MIT

#ifndef CARDINAL_VIRTIO_INPUT_H
#define CARDINAL_VIRTIO_INPUT_H

#include <stdint.h>
#include <stdbool.h>

#include "virtio.h"

#define VIRTIO_INPUT_QUEUE_LEN 32
#define VIRTIO_INPUT_NEV 32
#define VIRTIO_INPUT_EVENT_SIZE 8

#define VIRTIO_INPUT_Q_EVENT 0
#define VIRTIO_INPUT_Q_STATUS 1

// One 8-byte struct virtio_input_event, all little-endian on the wire.
// `value` is interpreted as a signed 32-bit integer (EV_REL deltas are signed).
typedef struct PACKED
{
    uint16_t type;
    uint16_t code;
    uint32_t value;
} virtio_input_event_t;

// evdev event types (Linux input-event-codes.h).
#define VIRTIO_INPUT_EV_SYN 0x00
#define VIRTIO_INPUT_EV_KEY 0x01
#define VIRTIO_INPUT_EV_REL 0x02
#define VIRTIO_INPUT_EV_ABS 0x03

// EV_REL codes.
#define VIRTIO_INPUT_REL_X 0x00
#define VIRTIO_INPUT_REL_Y 0x01
#define VIRTIO_INPUT_REL_HWHEEL 0x06
#define VIRTIO_INPUT_REL_WHEEL 0x08

// EV_ABS codes.
#define VIRTIO_INPUT_ABS_X 0x00
#define VIRTIO_INPUT_ABS_Y 0x01

// EV_KEY codes used for pointer buttons and keyboard probing.
#define VIRTIO_INPUT_BTN_LEFT 0x110
#define VIRTIO_INPUT_BTN_RIGHT 0x111
#define VIRTIO_INPUT_BTN_MIDDLE 0x112
#define VIRTIO_INPUT_KEY_ESC 0x01
#define VIRTIO_INPUT_KEY_A 0x1e

// Device-specific configuration (virtio_input_config) offsets.
// Write select@0 and subsel@1, then read size@2 and data@8.
#define VIRTIO_INPUT_CFG_ID_NAME 0x01
#define VIRTIO_INPUT_CFG_ID_SERIAL 0x02
#define VIRTIO_INPUT_CFG_EV_BITS 0x11
#define VIRTIO_INPUT_CFG_ABS_INFO 0x12

#define VIRTIO_INPUT_CFG_SELECT 0
#define VIRTIO_INPUT_CFG_SUBSEL 1
#define VIRTIO_INPUT_CFG_SIZE 2
#define VIRTIO_INPUT_CFG_DATA 8

// CoreInput pointer event indices, matching the PS/2 mouse convention.
#define VIRTIO_INPUT_AXIS_X 1
#define VIRTIO_INPUT_AXIS_Y 2
#define VIRTIO_INPUT_AXIS_WHEEL 3
#define VIRTIO_INPUT_BTN_LEFT_INDEX 4

typedef struct
{
    int32_t x;
    int32_t y;
    int32_t wheel;
    bool down;
    bool dirty_x;
    bool dirty_y;
    bool dirty_wheel;
    bool dirty_btn;
} virtio_input_pointer_state_t;

#endif
