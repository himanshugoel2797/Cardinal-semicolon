/**
 * Copyright (c) 2017 Himanshu Goel
 *
 * This software is released under the MIT License.
 * https://opensource.org/licenses/MIT
 */

#ifdef MULTIBOOT2

#include "platform/x86_64/pc/multiboot2.h"
#include "boot_information.h"

#include <cardinal/boot_info.h>
#include <stddef.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <types.h>

CardinalBootInfo bootInfo;

typedef struct multiboot_tag_framebuffer multiboot_tag_framebuffer;
typedef struct multiboot_tag_mmap multiboot_tag_mmap;
typedef struct multiboot_tag_new_acpi multiboot_tag_new_acpi;
typedef struct multiboot_tag_elf_sections multiboot_tag_elf_sections;
typedef struct multiboot_tag_module multiboot_tag_module;

#ifdef __TINYC__
// TinyCC-built kernel images are laid out by the in-tree image builder; it
// patches this sentinel with the end of .bss (physical address).
uint64_t tinycc_kernel_end_phys = 0x1111111111111111ULL;
#else
extern uint64_t _region_kernel_start_, _region_kernel_end_,
       _bootstrap_region_start, _bootstrap_region_end,
       _trampoline_region_start, _trampoline_region_end;
extern uint64_t KERNEL_VADDR;
#endif

static uint64_t kernel_start_phys, kernel_end_phys;

void ParseAndSaveBootInformation(void *boot_info, uint32_t magic) {

    if (magic != MULTIBOOT2_BOOTLOADER_MAGIC)
        PANIC("Multiboot2 magic number check failed.");

    if (boot_info == NULL)
        PANIC("Multiboot2 boot information is NULL.");

#ifdef __TINYC__
    kernel_start_phys = 0x200000UL;
    kernel_end_phys = tinycc_kernel_end_phys;
#else
    kernel_start_phys = (uint64_t)(&_region_kernel_start_);
    kernel_end_phys = (uint64_t)(&_region_kernel_end_);
#endif

    uint8_t *hdr_8 = (uint8_t *)boot_info;
    uint32_t total_size = *(uint32_t *)boot_info;

    memset(&bootInfo, 0, sizeof(CardinalBootInfo));

    if (total_size < sizeof(struct multiboot_tag)) {
        return;
    }

    for (uint32_t i = sizeof(uint32_t) * 2; i < total_size;) {
        if (total_size - i < sizeof(struct multiboot_tag))
            break;

        struct multiboot_tag *tag = (struct multiboot_tag *)&hdr_8[i];
        uint32_t val = tag->type;
        uint32_t tag_size = tag->size;

        if (tag_size < sizeof(struct multiboot_tag) ||
            tag_size > total_size - i)
            break;

        switch (val) {
        case MULTIBOOT_TAG_TYPE_MMAP: {
            DEBUG_PRINT("MMap Found!\r\n");

            if (tag_size < sizeof(multiboot_tag_mmap))
                break;

            multiboot_tag_mmap *mmap = (multiboot_tag_mmap *)&hdr_8[i];
            if (mmap->entry_size < sizeof(multiboot_memory_map_t))
                break;

            uint32_t data_size =
                tag_size - (uint32_t)sizeof(multiboot_tag_mmap);
            uint32_t entryCount = data_size / mmap->entry_size;

            CardinalMemMap *map = NULL;
            if (entryCount > 0) {
                if ((size_t)entryCount >
                    (size_t)-1 / sizeof(CardinalMemMap))
                    PANIC("Multiboot memory map too large.");
                map = malloc(sizeof(CardinalMemMap) * (size_t)entryCount);
                if (map == NULL)
                    PANIC("Failed to allocate multiboot memory map.");
                memset(map, 0, sizeof(CardinalMemMap) * (size_t)entryCount);
            }

            uint32_t mmap_entry = 0;
            for (uint32_t e = 0; e < entryCount; e++) {
                multiboot_memory_map_t *mmap_e =
                    (multiboot_memory_map_t *)((uint8_t *)mmap->entries +
                                               (size_t)e * mmap->entry_size);

                uint64_t addr = mmap_e->addr;
                uint64_t len = mmap_e->len;
                uint32_t type = mmap_e->type;

                //Check the address range and insert a split if necessary
                //Reserve everything below 2M
                if (addr < MiB(2)) {
                    uint64_t diff = MiB(2) - addr;
                    if (diff >= len) {
                        //skip this entry
                        continue;
                    }

                    addr += diff;
                    len -= diff;
                }

                //Reserve kernel memory
                if (addr >= kernel_start_phys && addr < kernel_end_phys) {
                    uint64_t diff = kernel_end_phys - addr;
                    if (len <= diff)
                        continue; //Skip this entry

                    addr += diff;
                    len -= diff;
                }

                if (len == 0)
                    continue;

                if (type == MULTIBOOT_MEMORY_AVAILABLE)
                    bootInfo.MemorySize += len;

                map[mmap_entry].addr = addr;
                map[mmap_entry].len = len;
                map[mmap_entry].type = (CardinalMemoryRegionType)type;
                mmap_entry++;
            }

            bootInfo.CardinalMemoryMap = map;
            bootInfo.CardinalMemoryMapCount = mmap_entry;
        }
        break;
        case MULTIBOOT_TAG_TYPE_FRAMEBUFFER: {
            DEBUG_PRINT("Framebuffer Found!\r\n");

            if (tag_size < sizeof(struct multiboot_tag_framebuffer_common))
                break;

            multiboot_tag_framebuffer *framebuffer =
                (multiboot_tag_framebuffer *)&hdr_8[i];
            bootInfo.FramebufferAddress = framebuffer->common.framebuffer_addr;
            bootInfo.FramebufferPitch = framebuffer->common.framebuffer_pitch;
            bootInfo.FramebufferWidth = framebuffer->common.framebuffer_width;
            bootInfo.FramebufferHeight = framebuffer->common.framebuffer_height;
            bootInfo.FramebufferBPP = framebuffer->common.framebuffer_bpp;

            // RGB colour field descriptors follow the common header.
            if (tag_size >=
                sizeof(struct multiboot_tag_framebuffer_common) + 6) {
                bootInfo.FramebufferRedFieldPosition =
                    framebuffer->color.rgb.framebuffer_red_field_position;
                bootInfo.FramebufferRedMaskSize =
                    framebuffer->color.rgb.framebuffer_red_mask_size;
                bootInfo.FramebufferGreenFieldPosition =
                    framebuffer->color.rgb.framebuffer_green_field_position;
                bootInfo.FramebufferGreenMaskSize =
                    framebuffer->color.rgb.framebuffer_green_mask_size;
                bootInfo.FramebufferBlueFieldPosition =
                    framebuffer->color.rgb.framebuffer_blue_field_position;
                bootInfo.FramebufferBlueMaskSize =
                    framebuffer->color.rgb.framebuffer_blue_mask_size;
            }
        }
        break;
        case MULTIBOOT_TAG_TYPE_ELF_SECTIONS: {
            DEBUG_PRINT("Elf Info Found!\r\n");

            if (tag_size < sizeof(multiboot_tag_elf_sections))
                break;

            multiboot_tag_elf_sections *elf =
                (multiboot_tag_elf_sections *)&hdr_8[i];
            if (elf->num > 0) {
                uint32_t remaining =
                    tag_size - (uint32_t)sizeof(multiboot_tag_elf_sections);
                if (elf->entsize == 0 ||
                    (uint64_t)elf->num >
                        (uint64_t)remaining / elf->entsize)
                    break;
            }

            bootInfo.elf_shdr_type = elf->type;
            bootInfo.elf_shdr_size = elf->size;
            bootInfo.elf_shdr_num = elf->num;
            bootInfo.elf_shdr_entsize = elf->entsize;
            bootInfo.elf_shdr_shndx = elf->shndx;
            bootInfo.elf_shdr_addr = (uint64_t)elf->sections;
        }
        break;
        case MULTIBOOT_TAG_TYPE_ACPI_OLD:
        case MULTIBOOT_TAG_TYPE_ACPI_NEW: {
            DEBUG_PRINT("RSDP Found!\r\n");

            if (tag_size < sizeof(multiboot_tag_new_acpi))
                break;

            multiboot_tag_new_acpi *acpi =
                (multiboot_tag_new_acpi *)&hdr_8[i];
            bootInfo.RSDPAddress = (uint64_t)acpi->rsdp;
        }
        break;
        case MULTIBOOT_TAG_TYPE_MODULE: {
            DEBUG_PRINT("Module Found!\r\n");

            if (tag_size < sizeof(multiboot_tag_module))
                break;

            multiboot_tag_module *module =
                (multiboot_tag_module *)&hdr_8[i];
            if (module->mod_end < module->mod_start)
                break;

            bootInfo.InitrdStartAddress = (uint64_t)module->mod_start;
            bootInfo.InitrdPhysStartAddress = (uint64_t)module->mod_start;
            bootInfo.InitrdLength =
                (uint64_t)(module->mod_end - module->mod_start);
        }
        break;
        case MULTIBOOT_TAG_TYPE_CMDLINE: {
            DEBUG_PRINT("CMDLINE Found!\r\n");

            if (tag_size < sizeof(struct multiboot_tag_string))
                break;

            struct multiboot_tag_string *cmd =
                (struct multiboot_tag_string *)&hdr_8[i];
            size_t max_len =
                tag_size - (uint32_t)sizeof(struct multiboot_tag_string);
            size_t copy_len = 0;
            while (copy_len < max_len && cmd->string[copy_len] != '\0')
                copy_len++;
            if (copy_len >= sizeof(bootInfo.Cmdline))
                copy_len = sizeof(bootInfo.Cmdline) - 1;
            if (copy_len > 0)
                memcpy(bootInfo.Cmdline, cmd->string, copy_len);
            bootInfo.Cmdline[copy_len] = '\0';
        }
        break;
        case MULTIBOOT_TAG_TYPE_BOOT_LOADER_NAME:
            DEBUG_PRINT("Boot Loader Name Found!\r\n");
            break;
        case MULTIBOOT_TAG_TYPE_END:
            DEBUG_PRINT("End Found!\r\n");
            return;
        default:{
            char c_[5];
            c_[0] = "0123456789ABCDEF"[(val >> 12) & 0xf];
            c_[1] = "0123456789ABCDEF"[(val >> 8) & 0xf];
            c_[2] = "0123456789ABCDEF"[(val >> 4) & 0xf];
            c_[3] = "0123456789ABCDEF"[(val & 0xf)];
            c_[4] = 0;
            DEBUG_PRINT("Unknown Found! 0x");
            DEBUG_PRINT(c_);
            DEBUG_PRINT("\r\n");
        }
            break;
        }

        uint64_t next = ((uint64_t)i + tag_size + 7u) & ~(uint64_t)7u;
        if (next > total_size)
            break;
        i = (uint32_t)next;
    }
}

CardinalBootInfo *GetBootInfo(void) {
    return &bootInfo;
}

#endif
