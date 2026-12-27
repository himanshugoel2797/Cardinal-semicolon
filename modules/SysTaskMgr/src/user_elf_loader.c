/**
 * Copyright (c) 2020 Himanshu Goel
 * 
 * This software is released under the MIT License.
 * https://opensource.org/licenses/MIT
 */

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#include <cardinal/local_spinlock.h>

#include "SysVirtualMemory/vmem.h"

#include "task_priv.h"
#include "error.h"
#include "elf.h"

#define ELF_USER_ADDR_LIMIT ((uint64_t)1 << 47)
#define ELF_PAGE_SIZE KiB(4)
#define ELF_MAX_SECTION_SIZE GiB(1)

static int elf_range_in_file(size_t elf_len, uint64_t off, uint64_t sz)
{
    if (off > (uint64_t)elf_len)
        return 0;
    if (sz > (uint64_t)elf_len - off)
        return 0;
    return 1;
}

static int elf_user_range_valid(uint64_t addr, uint64_t size)
{
    if (addr >= ELF_USER_ADDR_LIMIT)
        return 0;
    if (size > ELF_USER_ADDR_LIMIT - addr)
        return 0;
    return 1;
}

static int elf_map_page(cs_id task_id, uint64_t vaddr, task_map_perms_t perms)
{
    intptr_t phys = 0;
    if (task_virttophys(task_id, (intptr_t)vaddr, &phys) == CS_OK)
        return 0;

    cs_id shmem_id = 0;
    cs_error err = task_map(task_id, NULL, (intptr_t)vaddr, ELF_PAGE_SIZE,
                            task_map_none, perms, 0, 0, &shmem_id);
    if (err != CS_OK)
        return -1;
    if (task_virttophys(task_id, (intptr_t)vaddr, &phys) != CS_OK)
        return -1;
    return 0;
}

int user_elf_load(cs_id task_id, void *elf, size_t elf_len, void (**entry_point)(void *))
{
    if (elf == NULL)
        return -1;

    if (entry_point == NULL)
        return -1;

    if (elf_len < sizeof(Elf64_Ehdr))
        return -1;

    *entry_point = NULL;

    Elf64_Ehdr *hdr = elf;

    // Verify the header
    if (!elf_header_valid(hdr, ET_EXEC))
        return -1;
    if (hdr->e_ehsize < sizeof(Elf64_Ehdr) || (uint64_t)hdr->e_ehsize > (uint64_t)elf_len)
        return -1;

    if (hdr->e_shnum == 0)
        return -1;

    if (hdr->e_shentsize != sizeof(Elf64_Shdr))
        return -1;
    if (hdr->e_shoff == 0 || hdr->e_shoff > (uint64_t)elf_len)
        return -1;
    if ((hdr->e_shoff % sizeof(uint64_t)) != 0)
        return -1;
    uint64_t sh_bytes = (uint64_t)hdr->e_shnum * (uint64_t)sizeof(Elf64_Shdr);
    if (sh_bytes > (uint64_t)elf_len - hdr->e_shoff)
        return -1;
    Elf64_Shdr *shdr_root = (Elf64_Shdr *)((uint8_t *)hdr + hdr->e_shoff);

    // setup sections into target process
    for (uint32_t i = 0; i < hdr->e_shnum; i++)
    {
        Elf64_Shdr *shdr = &shdr_root[i];

        // Every non-NOBITS section's file data must lie inside the ELF image.
        if (shdr->sh_type != SHT_NOBITS)
        {
            if (!elf_range_in_file(elf_len, shdr->sh_offset, shdr->sh_size))
                return -1;
        }
        if (shdr->sh_link >= hdr->e_shnum)
            return -1;

        if (shdr->sh_type == SHT_NOBITS)
        {
            if (shdr->sh_size == 0)
                continue;

            if (shdr->sh_flags & SHF_ALLOC)
            {
                if (!elf_user_range_valid(shdr->sh_addr, shdr->sh_size))
                    return -1;

                uint64_t page_off = shdr->sh_addr & (ELF_PAGE_SIZE - 1);
                uint64_t span = page_off + shdr->sh_size;
                if (span < shdr->sh_size)
                    return -1;
                uint64_t dst_addr = shdr->sh_addr & ~(ELF_PAGE_SIZE - 1);
                uint64_t dst_sz = (span + (ELF_PAGE_SIZE - 1)) & ~(ELF_PAGE_SIZE - 1);
                if (dst_sz < span || dst_sz > ELF_MAX_SECTION_SIZE)
                    return -1;
                if (dst_addr >= ELF_USER_ADDR_LIMIT || dst_sz > ELF_USER_ADDR_LIMIT - dst_addr)
                    return -1;

                // Determine if mapping for each page exists
                // Create mapping for missing pages
                for (uint64_t j = 0; j < dst_sz; j += ELF_PAGE_SIZE)
                {
                    if (elf_map_page(task_id, dst_addr + j,
                                     task_map_perm_cachewriteback | task_map_perm_writeonly) != 0)
                        return -1;
                }
            }
        }
        else if (shdr->sh_type == SHT_SYMTAB)
        {
            if (shdr->sh_size == 0)
                continue;
            if (shdr->sh_entsize == 0 || shdr->sh_entsize < sizeof(Elf64_Sym))
                return -1;
            if ((shdr->sh_offset % sizeof(uint64_t)) != 0)
                return -1;

            uint64_t sym_count = shdr->sh_size / shdr->sh_entsize;

            for (uint64_t j = 0; j < sym_count; j++)
            {
                Elf64_Sym *sym = (Elf64_Sym *)((uint8_t *)hdr + shdr->sh_offset + j * shdr->sh_entsize);

                if (sym->st_shndx == SHN_UNDEF || sym->st_shndx == SHN_ABS ||
                    sym->st_shndx >= SHN_LORESERVE)
                    continue;
                if (sym->st_shndx >= hdr->e_shnum)
                    return -1;

                Elf64_Shdr *sec_shdr = &shdr_root[sym->st_shndx];

                if (ELF64_ST_TYPE(sym->st_info) == STT_FUNC)
                {
                    sym->st_value += sec_shdr->sh_addr;
                }
                else if (ELF64_ST_TYPE(sym->st_info) == STT_SECTION)
                {
                    sym->st_value += sec_shdr->sh_addr;
                }
                else if (ELF64_ST_TYPE(sym->st_info) == STT_OBJECT)
                {
                    sym->st_value += sec_shdr->sh_addr;
                }
            }
        }
        else if (shdr->sh_flags & SHF_ALLOC)
        {
            if (shdr->sh_size == 0)
                continue;

            if (!elf_user_range_valid(shdr->sh_addr, shdr->sh_size))
                return -1;

            // Round down target address to page boundary, and size must include
            // the page offset of sh_addr as well as sh_size.
            uint64_t page_off = shdr->sh_addr & (ELF_PAGE_SIZE - 1);
            uint64_t span = page_off + shdr->sh_size;
            if (span < shdr->sh_size)
                return -1;
            uint64_t dst_addr = shdr->sh_addr & ~(ELF_PAGE_SIZE - 1);
            uint64_t dst_sz = (span + (ELF_PAGE_SIZE - 1)) & ~(ELF_PAGE_SIZE - 1);
            if (dst_sz < span || dst_sz > ELF_MAX_SECTION_SIZE)
                return -1;
            if (dst_addr >= ELF_USER_ADDR_LIMIT || dst_sz > ELF_USER_ADDR_LIMIT - dst_addr)
                return -1;

            task_map_perms_t perms = (task_map_perms_t)(task_map_perm_cachewriteback |
                                     ((shdr->sh_flags & SHF_EXECINSTR) ? task_map_perm_execute
                                                                       : task_map_perm_writeonly));

            uint64_t copied = 0;
            for (uint64_t j = 0; j < dst_sz && copied < shdr->sh_size; j += ELF_PAGE_SIZE)
            {
                if (elf_map_page(task_id, dst_addr + j, perms) != 0)
                    return -1;

                intptr_t phys_dst_addr = 0;
                if (task_virttophys(task_id, (intptr_t)(dst_addr + j), &phys_dst_addr) != CS_OK)
                    return -1;

                intptr_t map_vaddr = vmem_phystovirt(phys_dst_addr, ELF_PAGE_SIZE, vmem_flags_cachewriteback);
                uint64_t page_dst_off = (j == 0) ? page_off : 0;
                uint64_t avail = ELF_PAGE_SIZE - page_dst_off;
                uint64_t remain = shdr->sh_size - copied;
                uint64_t cp_sz = (avail < remain) ? avail : remain;
                if (cp_sz == 0)
                    return -1;

                memcpy((uint8_t *)map_vaddr + page_dst_off,
                       (uint8_t *)hdr + shdr->sh_offset + copied,
                       (size_t)cp_sz);
                copied += cp_sz;
            }
            if (copied != shdr->sh_size)
                return -1;
        }
    }

    if (hdr->e_entry == 0 || hdr->e_entry >= ELF_USER_ADDR_LIMIT)
        return -1;
    intptr_t entry_phys = 0;
    if (task_virttophys(task_id, (intptr_t)hdr->e_entry, &entry_phys) != CS_OK)
        return -1;

    *entry_point = (void (*)(void *))hdr->e_entry;
    return 0;
}
