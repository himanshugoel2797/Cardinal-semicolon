// Copyright (c) 2017 Himanshu Goel
//
// This software is released under the MIT License.
// https://opensource.org/licenses/MIT
#ifndef MADT_ACPI_TABLE_H
#define MADT_ACPI_TABLE_H

#include "acpi_tables.h"
#include <stdint.h>
#include <types.h>

/**
 * \addtogroup acpi_tables ACPI Tables
 * @{
*/

//! The MADT
typedef struct PACKED {
    ACPISDTHeader h;
    uint32_t local_controller_addr;
    uint32_t flags;
    uint8_t entries[1];
} MADT;

//! Header for an entry in the MADT
typedef struct {
    uint8_t type;
    uint8_t entry_size;
} MADT_EntryHeader;

//! A Local APIC entry in the MADT
typedef struct PACKED {
    MADT_EntryHeader h;
    uint8_t processor_id;
    uint8_t apic_id;
    uint32_t flags;
} MADT_EntryLAPIC;
#define MADT_LAPIC_ENTRY_TYPE 0 //!< The type ID describing a Local APIC entry

//! A Local x2APIC entry in the MADT (ACPI 5.0+, type 9)
typedef struct PACKED {
    MADT_EntryHeader h;
    uint16_t reserved;
    uint32_t x2apic_id;
    uint32_t flags;
    uint32_t processor_id;
} MADT_EntryX2APIC;
#define MADT_X2APIC_ENTRY_TYPE 9 //!< The type ID describing a Local x2APIC entry

//! An IO APIC entry in the MADT
typedef struct PACKED {
    MADT_EntryHeader h;
    uint8_t io_apic_id;
    uint8_t reserved;
    uint32_t io_apic_base_addr;
    uint32_t global_sys_int_base;
} MADT_EntryIOAPIC;
#define MADT_IOAPIC_ENTRY_TYPE 1 //!< The type ID describing an IO APIC entry

//! An ISA override entry in the MADT
typedef struct PACKED {
    MADT_EntryHeader h;
    uint8_t bus_src;
    uint8_t irq_src;
    uint32_t global_sys_int;
    uint16_t flags;
} MADT_EntryISAOVR;
#define MADT_ISAOVER_ENTRY_TYPE                                                \
  2 //!< The type ID describing an ISA override entry

//! An IO APIC Non-Maskable Interrupt mapping entry in the MADT
typedef struct PACKED {
    MADT_EntryHeader h;
    uint16_t flags;
    uint32_t global_sys_int;
} MADT_EntryIOAPIC_NMI;
#define MADT_IOAPIC_NMI_ENTRY_TYPE                                             \
  3 //!< The type ID describing an IO APIC NMI mapping entry

//! A Local APIC Non-Maskable Interrupt mapping entry in the MADT
typedef struct PACKED {
    MADT_EntryHeader h;
    uint8_t apic_id;
    uint16_t flags;
    uint8_t lapic_lint;
} MADT_EntryAPIC_NMI;
#define MADT_APIC_NMI_ENTRY_TYPE                                               \
  4 //!< The type ID describing a Local APIC NMI mapping entry

/**@}*/

#endif /* end of include guard: _MADT_ACPI_TABLE_H_ */
