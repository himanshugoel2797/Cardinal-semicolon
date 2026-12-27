// Copyright (c) 2026 Himanshu Goel
//
// This software is released under the MIT License.
// https://opensource.org/licenses/MIT

#ifndef CARDINAL_SEMI_E1000E_STATE_H
#define CARDINAL_SEMI_E1000E_STATE_H

#include <stdint.h>
#include "CoreNetwork/driver.h"

// Legacy 16-byte RX descriptor:
//   bufaddr u64@0, length u16@8, checksum u16@10, status u8@12, errors u8@13,
//   special u16@14.
typedef struct
{
    uint32_t buf_lo;
    uint32_t buf_hi;
    uint16_t length;
    uint16_t checksum;
    uint8_t status;
    uint8_t errors;
    uint16_t special;
} e1000e_rx_desc_t;

// Legacy 16-byte TX descriptor:
//   bufaddr u64@0, length u16@8, cso u8@10, cmd u8@11, status u8@12, css u8@13,
//   special u16@14.
typedef struct
{
    uint32_t buf_lo;
    uint32_t buf_hi;
    uint16_t length;
    uint8_t cso;
    uint8_t cmd;
    uint8_t status;
    uint8_t css;
    uint16_t special;
} e1000e_tx_desc_t;

_Static_assert(sizeof(e1000e_rx_desc_t) == 16, "e1000e RX descriptor must be 16 bytes");
_Static_assert(sizeof(e1000e_tx_desc_t) == 16, "e1000e TX descriptor must be 16 bytes");

#define E1000E_NRX 32
#define E1000E_NTX 32
#define E1000E_PKT_SIZE 2048
#define E1000E_DESC_SIZE 16
#define E1000E_RX_RING_SIZE (E1000E_NRX * E1000E_DESC_SIZE)
#define E1000E_TX_RING_SIZE (E1000E_NTX * E1000E_DESC_SIZE)
#define E1000E_RX_BUF_SIZE (E1000E_NRX * E1000E_PKT_SIZE)
#define E1000E_TX_BUF_SIZE (E1000E_NTX * E1000E_PKT_SIZE)

typedef struct
{
    volatile uint8_t *memar;

    uintptr_t rx_ring_phys;
    uintptr_t tx_ring_phys;
    uintptr_t rx_buf_phys;
    uintptr_t tx_buf_phys;

    volatile e1000e_rx_desc_t *rx_ring;
    volatile e1000e_tx_desc_t *tx_ring;
    uint8_t *rx_buf;
    uint8_t *tx_buf;

    uint32_t tx_free_idx;
    uint32_t rx_drops;
    uint32_t tx_drops;
    int has_msi;
    int lock;
    void *net_handle;
} e1000e_state_t;

static inline uint32_t e1000e_read32(volatile uint8_t *base, uint32_t off)
{
    return *(volatile uint32_t *)(base + off);
}

static inline void e1000e_write32(volatile uint8_t *base, uint32_t off, uint32_t val)
{
    *(volatile uint32_t *)(base + off) = val;
}

int e1000e_init(e1000e_state_t *state);
void e1000e_enable_interrupts(e1000e_state_t *state);
void e1000e_intr_routine(int isr);
void e1000e_rx_poll(void *arg);

#endif
