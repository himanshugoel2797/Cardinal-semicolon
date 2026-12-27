// Copyright (c) 2026 Himanshu Goel
//
// This software is released under the MIT License.
// https://opensource.org/licenses/MIT

#ifndef CARDINAL_VIRTIO_RNG_H
#define CARDINAL_VIRTIO_RNG_H

#include <stddef.h>
#include <stdint.h>

#define VIRTIO_RNG_CHUNK_SIZE 64
#define VIRTIO_RNG_QUEUE_LEN 64

// Fill out[0..n) with entropy from the virtio-rng device (PCI 1af4:1044).
//
// Returns 0 on success and -1 if the device is unavailable, the queue is not
// up, or a bounded wait for the device times out. Each 64-byte device chunk is
// buffered, so small requests drain leftover bytes without another round-trip.
int virtio_rng_bytes(uint8_t *out, size_t n);

#endif
