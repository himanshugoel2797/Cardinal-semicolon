/**
 * Copyright (c) 2017 Himanshu Goel
 *
 * This software is released under the MIT License.
 * https://opensource.org/licenses/MIT
 */

#include "acpi/acpi_tables.h"
#include "acpi/madt.h"
#include "acpi/fadt.h"
#include "acpi/hpet.h"
#include "acpi/mcfg.h"

#include "registry.h"
#include "SysVirtualMemory/vmem.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <types.h>

#include "elf.h"

#define ACPI_MAP_SIZE MiB(2)

static intptr_t (*vmem_phystovirt_ptr)(intptr_t, size_t, int);
static RSDPDescriptor20 *rsdp;

static void *acpi_map_phys(uint64_t phys)
{
    if (phys == 0 || vmem_phystovirt_ptr == NULL)
        return NULL;
    intptr_t v = vmem_phystovirt_ptr((intptr_t)phys, ACPI_MAP_SIZE, vmem_flags_cachewriteback);
    if (v == 0 || v == (intptr_t)-1)
        return NULL;
    return (void *)v;
}

bool ACPITables_ValidateChecksum(ACPISDTHeader *header)
{
    if (header == NULL)
        return false;
    if (header->Length < (uint32_t)sizeof(ACPISDTHeader) || header->Length > (uint32_t)ACPI_MAP_SIZE)
        return false;

    uint8_t sum = 0;
    for (uint32_t i = 0; i < header->Length; i++)
        sum += ((char *)header)[i];

    return sum == 0;
}

void *ACPITables_FindTable(const char *table_name)
{
    if (rsdp == NULL || table_name == NULL || vmem_phystovirt_ptr == NULL)
        return NULL;

    if (rsdp->firstPart.Revision != ACPI_VERSION_1 && rsdp->XsdtAddress)
    {
        XSDT *xsdt = (XSDT *)acpi_map_phys(rsdp->XsdtAddress);
        if (xsdt == NULL)
            return NULL;
        if (memcmp(xsdt->h.Signature, "XSDT", 4) != 0 ||
            !ACPITables_ValidateChecksum(&xsdt->h))
            return NULL;

        int entries = XSDT_GET_POINTER_COUNT((xsdt->h));

        for (int i = 0; i < entries; i++)
        {
            if (xsdt->PointerToOtherSDT[i] == 0)
                continue;
            ACPISDTHeader *h = (ACPISDTHeader *)acpi_map_phys(xsdt->PointerToOtherSDT[i]);
            if (h == NULL)
                continue;
            if (!ACPITables_ValidateChecksum(h))
                continue;
            if (!memcmp(h->Signature, table_name, 4))
                return (void *)h;
        }
    }
    else
    {
        if (rsdp->firstPart.RsdtAddress == 0)
            return NULL;
        RSDT *rsdt = (RSDT *)acpi_map_phys(rsdp->firstPart.RsdtAddress);
        if (rsdt == NULL)
            return NULL;
        if (memcmp(rsdt->h.Signature, "RSDT", 4) != 0 ||
            !ACPITables_ValidateChecksum(&rsdt->h))
            return NULL;

        int entries = RSDT_GET_POINTER_COUNT((rsdt->h));

        for (int i = 0; i < entries; i++)
        {
            if (rsdt->PointerToOtherSDT[i] == 0)
                continue;
            ACPISDTHeader *h = (ACPISDTHeader *)acpi_map_phys(rsdt->PointerToOtherSDT[i]);
            if (h == NULL)
                continue;
            if (!ACPITables_ValidateChecksum(h))
                continue;
            if (!memcmp(h->Signature, table_name, 4))
                return (void *)h;
        }
    }

    return NULL;
}

static int save_lapic(uint32_t idx, uint32_t processor_id, uint32_t apic_id)
{
    char idx_str[10] = "";
    char key_str[256] = "HW/LAPIC/";
    char *key_idx = strncat(key_str, itoa(idx, idx_str, 16), 255);

    if (registry_createdirectory("HW/LAPIC", idx_str) != CS_OK)
        return -26;

    if (registry_addkey_uint(key_idx, "PROCESSOR ID", processor_id) != CS_OK)
        return -27;

    if (registry_addkey_uint(key_idx, "APIC ID", apic_id) != CS_OK)
        return -28;

    return 0;
}

static int save_ioapic(uint32_t idx, MADT_EntryIOAPIC *ioapic)
{
    char idx_str[10] = "";
    char key_str[256] = "HW/IOAPIC/";
    char *key_idx = strncat(key_str, itoa(idx, idx_str, 16), 255);

    if (registry_createdirectory("HW/IOAPIC", idx_str) != CS_OK)
        return -22;

    if (registry_addkey_uint(key_idx, "ID", ioapic->io_apic_id) != CS_OK)
        return -23;

    if (registry_addkey_uint(key_idx, "BASE_ADDR", ioapic->io_apic_base_addr) != CS_OK)
        return -24;

    if (registry_addkey_uint(key_idx, "GLOBAL_INTR_BASE", ioapic->global_sys_int_base) != CS_OK)
        return -25;

    return 0;
}

static int save_isaovr(uint32_t ioapic_cnt, MADT_EntryISAOVR *isaovr)
{
    // Find the IOAPIC with the largest GSI base <= the override's GSI.  (The
    // old code compared the offset against the IOAPIC index and defaulted to
    // index 0, so multi-IOAPIC systems attached overrides to the wrong chip.)
    int chosen = -1;
    uint64_t chosen_base = 0;
    for (uint32_t i = 0; i < ioapic_cnt; i++)
    {
        char idx_str[10] = "";
        char key_str[256] = "HW/IOAPIC/";
        char *key_idx = strncat(key_str, itoa(i, idx_str, 16), 255);

        uint64_t intr_base = 0;
        if (registry_readkey_uint(key_idx, "GLOBAL_INTR_BASE", &intr_base) != CS_OK)
            return -15;

        if (intr_base <= isaovr->global_sys_int &&
            (chosen < 0 || intr_base > chosen_base))
        {
            chosen = (int)i;
            chosen_base = intr_base;
        }
    }

    if (chosen < 0)
        return -15;

    // Verify the GSI maps to a valid IOAPIC pin (standard IOAPICs expose at
    // most 24 redirection entries).
    uint64_t pin = isaovr->global_sys_int - chosen_base;
    if (pin >= 24)
        return -15;

    char idx_str[10] = "";
    char idx2_str[10] = "";
    char key_str[256] = "HW/IOAPIC/";
    char *key_idx = strncat(key_str, itoa((uint32_t)chosen, idx_str, 16), 255);

    int err = registry_createdirectory(key_idx, "OVERRIDE");
    if (err != CS_OK && err != CS_EXISTS)
        return -16;

    key_idx = strncat(key_str, "/OVERRIDE", 255);
    itoa(isaovr->global_sys_int, idx2_str, 16);

    if (registry_createdirectory(key_idx, idx2_str) != CS_OK)
        return -17;

    key_idx = strncat(key_str, "/", 255);
    key_idx = strncat(key_str, idx2_str, 255);

    if (registry_addkey_uint(key_idx, "IRQ", isaovr->irq_src) != CS_OK)
        return -18;

    if (registry_addkey_uint(key_idx, "BUS", isaovr->bus_src) != CS_OK)
        return -19;

    if (registry_addkey_bool(key_idx, "ACTIVE_LOW", isaovr->flags & 2) != CS_OK)
        return -20;

    if (registry_addkey_bool(key_idx, "LEVEL_TRIGGER", isaovr->flags & 8) != CS_OK)
        return -21;

    return 0;
}

int WEAK print_uint64(uint64_t v, uint8_t base);
int preinit_acpi()
{
    intptr_t rsdp_addr = 0;
    if (registry_readkey_uint("HW/BOOTINFO", "RSDPADDR", (uint64_t *)&rsdp_addr) != CS_OK ||
        rsdp_addr == 0)
        return -1;

    const uint8_t *p = (const uint8_t *)(uintptr_t)rsdp_addr;
    if (memcmp(p, RSDP_EXPECTED_SIG, 8) != 0)
        return -1;

    uint8_t sum = 0;
    for (int i = 0; i < 20; i++)
        sum = (uint8_t)(sum + p[i]);
    if (sum != 0)
        return -1;

    uint8_t revision = p[15];
    size_t copy_len = 20;
    if (revision >= ACPI_VERSION_2) {
        uint32_t len = 0;
        memcpy(&len, p + 20, sizeof(len));
        if (len < (uint32_t)sizeof(RSDPDescriptor20) || len > 4096)
            return -1;
        sum = 0;
        for (uint32_t i = 0; i < len; i++)
            sum = (uint8_t)(sum + p[i]);
        if (sum != 0)
            return -1;
        copy_len = sizeof(RSDPDescriptor20);
    }

    // Copy only the revision-appropriate prefix; an ACPI 1.0 RSDP is 20 bytes
    // and must not be read/copied as a 36-byte 2.0 structure.
    rsdp = malloc(sizeof(RSDPDescriptor20));
    if (rsdp == NULL)
        return -1;
    memset(rsdp, 0, sizeof(RSDPDescriptor20));
    memcpy(rsdp, p, copy_len);

    DEBUG_PRINT("RSDP at: ");
    print_uint64((uint64_t)(uintptr_t)p, 16);

    if (revision >= ACPI_VERSION_2) {
        DEBUG_PRINT("XSDT at: ");
        print_uint64((uint64_t)rsdp->XsdtAddress, 16);
    }

    print_hexdump((uint8_t *)p, (int)copy_len);
    print_hexdump((uint8_t *)rsdp, (int)copy_len);

    return 0;
}

static bool madt_entry_ok(uint32_t i, uint32_t len, const MADT_EntryHeader *hdr)
{
    if (i + (uint32_t)sizeof(MADT_EntryHeader) > len)
        return false;
    uint32_t esz = hdr->entry_size;
    if (esz < (uint32_t)sizeof(MADT_EntryHeader))
        return false;
    if (i + esz > len)
        return false;
    return true;
}

int acpi_init()
{
    vmem_phystovirt_ptr = elf_resolvefunction("vmem_phystovirt");
    if (vmem_phystovirt_ptr == NULL)
        return -1;

    if (registry_createdirectory("HW", "ACPI") != CS_OK)
        return -1;

    {
        if (registry_createdirectory("HW", "LAPIC") != CS_OK)
            return -2;

        if (registry_createdirectory("HW", "IOAPIC") != CS_OK)
            return -3;

        MADT *madt = ACPITables_FindTable(MADT_SIG);
        if (madt == NULL)
            return -4;
        if (madt->h.Length < (uint32_t)offsetof(MADT, entries))
            return -4;

        uint32_t len = madt->h.Length - (uint32_t)offsetof(MADT, entries);
        uint32_t lapic_cnt = 0;
        uint32_t ioapic_cnt = 0;

        //Apply LAPICs and IOAPICs
        for (uint32_t i = 0; i < len;)
        {
            MADT_EntryHeader *hdr = (MADT_EntryHeader *)&madt->entries[i];
            if (!madt_entry_ok(i, len, hdr))
                return -30;

            switch (hdr->type)
            {
            case MADT_LAPIC_ENTRY_TYPE:
            {
                if ((uint32_t)hdr->entry_size < (uint32_t)sizeof(MADT_EntryLAPIC))
                    return -30;
                MADT_EntryLAPIC *lapic = (MADT_EntryLAPIC *)hdr;
                // Bit 0 is Processor Enabled: disabled LAPICs must not be
                // recorded, or mp_init will send INIT/SIPI to an absent CPU
                // and wait forever.
                if (lapic->flags & 1)
                {
                    int err = save_lapic(lapic_cnt++, lapic->processor_id,
                                         lapic->apic_id);
                    if (err != 0)
                        return err;
                }
            }
            break;
            case MADT_X2APIC_ENTRY_TYPE:
            {
                if ((uint32_t)hdr->entry_size < (uint32_t)sizeof(MADT_EntryX2APIC))
                    return -30;
                MADT_EntryX2APIC *x2 = (MADT_EntryX2APIC *)hdr;
                if (x2->flags & 1)
                {
                    int err = save_lapic(lapic_cnt++, x2->processor_id,
                                         x2->x2apic_id);
                    if (err != 0)
                        return err;
                }
            }
            break;
            case MADT_IOAPIC_ENTRY_TYPE:
            {
                if ((uint32_t)hdr->entry_size < (uint32_t)sizeof(MADT_EntryIOAPIC))
                    return -30;
                int err = save_ioapic(ioapic_cnt++, (MADT_EntryIOAPIC *)hdr);
                if (err != 0)
                    return err;
            }
            break;
            }

            i += hdr->entry_size;
        }

        //Apply ISA overrides
        for (uint32_t i = 0; i < len;)
        {
            MADT_EntryHeader *hdr = (MADT_EntryHeader *)&madt->entries[i];
            if (!madt_entry_ok(i, len, hdr))
                return -30;

            if (hdr->type == MADT_ISAOVER_ENTRY_TYPE)
            {
                if ((uint32_t)hdr->entry_size < (uint32_t)sizeof(MADT_EntryISAOVR))
                    return -30;
                int err = save_isaovr(ioapic_cnt, (MADT_EntryISAOVR *)hdr);
                if (err != 0)
                    return err;
            }

            i += hdr->entry_size;
        }

        if (registry_addkey_uint("HW/IOAPIC", "COUNT", ioapic_cnt) != CS_OK)
            return -5;

        if (registry_addkey_uint("HW/LAPIC", "COUNT", lapic_cnt) != CS_OK)
            return -6;
    }

    {
        FADT *fadt = ACPITables_FindTable(FADT_SIG);
        bool has_8042 = true;
        if (fadt != NULL && fadt->h.Revision > 1 &&
            fadt->h.Length >= (uint32_t)(offsetof(FADT, BootArchitectureFlags) +
                                  sizeof(fadt->BootArchitectureFlags)))
            has_8042 = (fadt->BootArchitectureFlags & 2) != 0;

        if (registry_createdirectory("HW", "FADT") != CS_OK)
            return -7;

        if (registry_addkey_bool("HW/FADT", "8042", has_8042) != CS_OK)
            return -8;
    }

    {
        HPET *hpet = ACPITables_FindTable(HPET_SIG);

        if (hpet != NULL && hpet->h.Length >= (uint32_t)sizeof(HPET))
        {
            if (registry_createdirectory("HW", "HPET") != CS_OK)
                return -9;

            if (registry_addkey_uint("HW/HPET", "REVISION", hpet->RevisionID) != CS_OK)
                return -10;

            if (registry_addkey_uint("HW/HPET", "COMPARATOR_COUNT", hpet->ComparatorCount) != CS_OK)
                return -11;

            if (registry_addkey_bool("HW/HPET", "COUNTER_64BIT", hpet->CounterIs64Bit) != CS_OK)
                return -12;

            if (registry_addkey_bool("HW/HPET", "LEGACY_REPLACEMENT", hpet->LegacyReplacement) != CS_OK)
                return -13;

            if (registry_addkey_uint("HW/HPET", "VENDOR", hpet->VendorID) != CS_OK)
                return -14;

            if (registry_addkey_uint("HW/HPET", "ADDRESS", hpet->Address.address) != CS_OK)
                return -15;

            if (registry_addkey_uint("HW/HPET", "MINIMUM_TICK", hpet->MinimumTick) != CS_OK)
                return -16;
        }
    }

    return 0;
}
