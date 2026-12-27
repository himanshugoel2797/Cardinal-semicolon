// Copyright (c) 2026 Himanshu Goel
//
// This software is released under the MIT License.
// https://opensource.org/licenses/MIT

#ifndef CARDINAL_VIRTIO_CONSOLE_H
#define CARDINAL_VIRTIO_CONSOLE_H

#include <stdint.h>

#define VIRTIO_CONSOLE_QUEUE_LEN 64
#define VIRTIO_CONSOLE_RX_BUFS 8
#define VIRTIO_CONSOLE_RX_BUF_SIZE 128
#define VIRTIO_CONSOLE_TX_BUF_SIZE 256

// Write data to the single-port virtio-console transmit queue (queue 1).
// Payloads larger than the internal TX buffer are sent in chunks. Returns the
// number of bytes transmitted on success, or -1 if the device is unavailable
// or a bounded wait for the device times out.
int virtio_console_write(const char *data, int len);

// Read back the columns/rows advertised by the device config space. Either
// pointer may be NULL.
void virtio_console_get_size(uint16_t *cols, uint16_t *rows);

#endif
