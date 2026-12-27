// Copyright (c) 2026 Himanshu Goel
//
// This software is released under the MIT License.
// https://opensource.org/licenses/MIT

#ifndef CARDINAL_SEMI_E1000E_REGISTERS_H
#define CARDINAL_SEMI_E1000E_REGISTERS_H

// Intel e1000 / e1000e legacy register map (MMIO BAR0).

// --- register offsets --------------------------------------------------------
#define E1000E_CTRL 0x0000
#define E1000E_STATUS 0x0008
#define E1000E_EERD 0x0014
#define E1000E_ICR 0x00C0
#define E1000E_IMS 0x00D0
#define E1000E_IMC 0x00D8
#define E1000E_RCTL 0x0100
#define E1000E_TCTL 0x0400
#define E1000E_TIPG 0x0410
#define E1000E_RDBAL 0x2800
#define E1000E_RDBAH 0x2804
#define E1000E_RDLEN 0x2808
#define E1000E_RDH 0x2810
#define E1000E_RDT 0x2818
#define E1000E_TDBAL 0x3800
#define E1000E_TDBAH 0x3804
#define E1000E_TDLEN 0x3808
#define E1000E_TDH 0x3810
#define E1000E_TDT 0x3818
#define E1000E_RAL0 0x5400
#define E1000E_RAH0 0x5404

// --- CTRL bits ---------------------------------------------------------------
#define E1000E_CTRL_RST (1u << 26)   // software reset (self-clearing)
#define E1000E_CTRL_SLU (1u << 6)    // set link up
#define E1000E_CTRL_ASDE (1u << 5)   // auto-speed-detect enable

// --- STATUS bits -------------------------------------------------------------
#define E1000E_STATUS_LU (1u << 1)   // link up

// --- RCTL bits ---------------------------------------------------------------
#define E1000E_RCTL_EN (1u << 1)     // receiver enable
#define E1000E_RCTL_BAM (1u << 15)   // broadcast accept
#define E1000E_RCTL_SECRC (1u << 26) // strip ethernet CRC
// BSIZE bits[17:16]: 00 = 2048, 01 = 1024, 10 = 512, 11 = 256 (x16 if BSEX).
#define E1000E_RCTL_BSIZE_2048 0u

// --- TCTL bits / fields ------------------------------------------------------
#define E1000E_TCTL_EN (1u << 1)        // transmit enable
#define E1000E_TCTL_PSP (1u << 3)       // pad short packets
// Collision threshold (CT) bits[11:4] = 0x0F; collision distance (COLD)
// bits[21:12] = 0x40 (full-duplex), Intel-manual recommended values.
#define E1000E_TCTL_CT (0x0Fu << 4)
#define E1000E_TCTL_COLD (0x40u << 12)
// Recommended TIPG for copper: IPGT=10, IPGR1=8, IPGR2=6 -> 0x0060200A.
#define E1000E_TIPG_VALUE 0x0060200Au

// --- EERD (EEPROM read) ------------------------------------------------------
#define E1000E_EERD_START (1u << 0)
#define E1000E_EERD_DONE (1u << 4)
#define E1000E_EERD_ADDR_SHIFT 8u
#define E1000E_EERD_DATA_SHIFT 16u

// --- RAH0 --------------------------------------------------------------------
#define E1000E_RAH_AV (1u << 31) // address valid

// --- interrupt causes / mask bits --------------------------------------------
#define E1000E_ICR_LSC (1u << 2)   // link status change
#define E1000E_ICR_RXO (1u << 6)   // receiver overrun
#define E1000E_ICR_RXT0 (1u << 7)  // receiver timer (rx done)
#define E1000E_IMS_VALUE (E1000E_ICR_RXT0 | E1000E_ICR_RXO | E1000E_ICR_LSC)

// --- legacy descriptor status / command bits ---------------------------------
#define E1000E_RXD_STAT_DD (1u << 0) // descriptor done
#define E1000E_RXD_STAT_EOP (1u << 1) // end of packet

#define E1000E_TXD_CMD_EOP (1u << 0)
#define E1000E_TXD_CMD_IFCS (1u << 1) // insert FCS/CRC
#define E1000E_TXD_CMD_RS (1u << 3)   // report status (writes DD back)
#define E1000E_TXD_STAT_DD (1u << 0)  // descriptor done

#endif
