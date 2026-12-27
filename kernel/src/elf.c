/**
 * Copyright (c) 2017 Himanshu Goel
 *
 * This software is released under the MIT License.
 * https://opensource.org/licenses/MIT
 */

#include "elf.h"
#include "boot_information.h"
#include "symbol_db.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <types.h>

static uintptr_t loaded_modules[512];
static int loaded_modules_idx = 0;

static bool Elf64_RangeValid(size_t total, uint64_t offset, uint64_t length)
{
    if (offset > total)
        return false;
    if (length > (uint64_t)total - offset)
        return false;
    return true;
}

static bool Elf64_SectionTableValid(const Elf64_Ehdr *hdr, size_t elf_len)
{
    if (elf_len < sizeof(Elf64_Ehdr))
        return false;
    if (hdr->e_shentsize != sizeof(Elf64_Shdr))
        return false;
    if (hdr->e_shnum == 0)
        return false;
    if (hdr->e_shoff > elf_len)
        return false;
    if ((uint64_t)hdr->e_shnum >
        ((uint64_t)elf_len - hdr->e_shoff) / sizeof(Elf64_Shdr))
        return false;
    return true;
}

static bool Elf64_StringValid(const Elf64_Shdr *strtab, uint64_t offset)
{
    if (strtab == NULL || strtab->sh_addr == 0)
        return false;
    if (offset >= strtab->sh_size)
        return false;

    const char *str = (const char *)strtab->sh_addr + offset;
    size_t max_len = (size_t)(strtab->sh_size - offset);
    for (size_t i = 0; i < max_len; i++)
        if (str[i] == '\0')
            return true;
    return false;
}

static bool Elf64_StringEquals(const Elf64_Shdr *strtab, uint64_t offset,
                               const char *expected)
{
    if (!Elf64_StringValid(strtab, offset))
        return false;

    size_t max_len = (size_t)(strtab->sh_size - offset);
    size_t expected_len = strlen(expected);
    if (expected_len >= max_len)
        return false;

    const char *str = (const char *)strtab->sh_addr + offset;
    return strncmp(str, expected, expected_len + 1) == 0;
}

static bool Elf64_SymbolValid(const Elf64_Ehdr *hdr, const Elf64_Shdr *strtab,
                              const Elf64_Sym *sym)
{
    if (sym == NULL)
        return false;
    if (!Elf64_StringValid(strtab, sym->st_name))
        return false;

    if (sym->st_shndx == SHN_ABS || sym->st_shndx == SHN_UNDEF)
        return true;
    if (sym->st_shndx >= SHN_LORESERVE)
        return false;
    return sym->st_shndx < hdr->e_shnum;
}

static uint64_t Elf64_SymCount(const Elf64_Shdr *symtab)
{
    if (symtab->sh_entsize < sizeof(Elf64_Sym))
        return 0;
    return symtab->sh_size / symtab->sh_entsize;
}

static int Elf64_GetSymbolValue(Elf64_Ehdr *hdr NONNULL, size_t elf_len,
                                Elf64_Shdr *shdr NONNULL, uint64_t symbol,
                                uint64_t *ret NONNULL)
{
    if (symbol == SHN_UNDEF)
    {
        *ret = 0;
        return 0;
    }

    if (!Elf64_SectionTableValid(hdr, elf_len))
        return -1;

    Elf64_Shdr *shdr_root = (Elf64_Shdr *)((uint8_t *)hdr + hdr->e_shoff);
    Elf64_Shdr *symtab = shdr;

    if (symtab->sh_type != SHT_SYMTAB)
        return -1;
    if (symtab->sh_entsize < sizeof(Elf64_Sym))
        return -1;
    if (symtab->sh_link >= hdr->e_shnum)
        return -1;

    Elf64_Shdr *strtab = &shdr_root[symtab->sh_link];
    if (strtab->sh_type != SHT_STRTAB || strtab->sh_addr == 0)
        return -1;

    uint64_t sym_count = Elf64_SymCount(symtab);
    if (symbol >= sym_count)
        return -1;
    if (symtab->sh_addr == 0)
        return -1;
    if (!Elf64_RangeValid((size_t)symtab->sh_size,
                          symbol * symtab->sh_entsize, sizeof(Elf64_Sym)))
        return -1;

    Elf64_Sym *sym =
        (Elf64_Sym *)(symtab->sh_addr + symtab->sh_entsize * symbol);
    if (!Elf64_SymbolValid(hdr, strtab, sym))
        return -1;

    if (sym->st_shndx == SHN_ABS)
    {
        *ret = sym->st_value;
        return 0;
    }
    else if (sym->st_shndx == SHN_UNDEF &&
             ELF64_ST_TYPE(sym->st_info) == STT_NOTYPE)
    {
        Elf64_Shdr *m_hdr = NULL;
        Elf64_Sym *m_sym = NULL;

        if (symboldb_findmatch(strtab, symtab, sym, &m_hdr, &m_sym) != 0 ||
            m_sym == NULL)
            return -1;

        *ret = m_sym->st_value;
        return 0;
    }
    else if (ELF64_ST_TYPE(sym->st_info) == STT_FUNC)
    {
        *ret = sym->st_value;
        return 0;
    }
    else if (ELF64_ST_TYPE(sym->st_info) == STT_OBJECT)
    {
        *ret = sym->st_value;
        return 0;
    }
    else if (ELF64_ST_TYPE(sym->st_info) == STT_SECTION)
    {
        *ret = sym->st_value;
        return 0;
    }
    else
    {
        if (sym->st_shndx >= hdr->e_shnum)
            return -1;
        *ret = (uint64_t)hdr + sym->st_value +
               shdr_root[sym->st_shndx].sh_offset;
        return 0;
    }
}

static int Elf64_PerformRelocation(Elf64_Ehdr *hdr NONNULL, size_t elf_len,
                                   Elf64_Addr offset, Elf64_Xword info,
                                   Elf64_Sxword addend,
                                   Elf64_Shdr *sym_shdr NONNULL,
                                   Elf64_Shdr *sec_shdr NONNULL)
{
    uint64_t width = 0;
    switch (ELF64_R_TYPE(info))
    {
    case R_AMD64_NONE:
        width = 0;
        break;
    case R_AMD64_32:
    case R_AMD64_32S:
    case R_AMD64_PC32:
    case R_AMD64_PLT32:
    case R_AMD64_GOTPCREL:
        width = 4;
        break;
    case R_AMD64_64:
    case R_AMD64_PC64:
        width = 8;
        break;
    default:
        return -1;
    }

    if (offset > sec_shdr->sh_size || width > sec_shdr->sh_size - offset)
        return -1;
    if (ELF64_R_TYPE(info) == R_AMD64_GOTPCREL && offset < 2)
        return -1;

    uintptr_t addr;
    if (sec_shdr->sh_type == SHT_NOBITS)
    {
        if (sec_shdr->sh_addr == 0)
            return -1;
        addr = (uintptr_t)sec_shdr->sh_addr;
    }
    else
    {
        if (!Elf64_RangeValid(elf_len, sec_shdr->sh_offset,
                              sec_shdr->sh_size))
            return -1;
        addr = (uintptr_t)hdr + (uintptr_t)sec_shdr->sh_offset;
    }

    uintptr_t ref_val = addr + (uintptr_t)offset;
    uint8_t *ref = (uint8_t *)ref_val;

    uint64_t symval = 0;
    if (ELF64_R_SYM(info) != SHN_UNDEF)
    {
        // get the symbol value
        if (Elf64_GetSymbolValue(hdr, elf_len, sym_shdr,
                                 ELF64_R_SYM(info), &symval))
            return -1;
    }
    switch (ELF64_R_TYPE(info))
    {
    case R_AMD64_NONE:
        break;
    case R_AMD64_32:
    {
        uint32_t result = (uint32_t)symval + (uint32_t)addend;
        memcpy(ref, &result, sizeof(result));
    }
    break;
    case R_AMD64_32S:
    {
        int32_t result = (int32_t)symval + (int32_t)addend;
        memcpy(ref, &result, sizeof(result));
    }
    break;
    case R_AMD64_64:
    {
        uint64_t result = symval + addend;
        memcpy(ref, &result, sizeof(result));
    }
    break;

    case R_AMD64_PC32:
    {
        uint32_t result = (uint32_t)(symval + addend - ref_val);
        memcpy(ref, &result, sizeof(result));
    }
    break;
    case R_AMD64_PC64:
    {
        uint64_t result = (symval + addend - ref_val);
        memcpy(ref, &result, sizeof(result));
    }
    break;

    case R_AMD64_PLT32:
    {
        uint32_t result = (symval + addend - ref_val);
        memcpy(ref, &result, sizeof(result));
    }
    break;
    case R_AMD64_GOTPCREL:
    {
        uint32_t result = (symval + addend - ref_val);
        memcpy(ref, &result, sizeof(result));
        if (*(ref - 2) == 0x8b)
            *(ref - 2) = 0x8d; // Convert to LEA instruction
        else
            return -1;
    }
    break;
    default:
        return -1;
    }

    return 0;
}

int elf_installkernelsymbols()
{
    // Obtain the function symbols from the kernel and add their offsets to the
    // table of resolvable functions

    // Update this table with every loaded module, ignore the 'module_init'
    // functions, make those be the entry point returned by elf64Load
    CardinalBootInfo *bInfo = GetBootInfo();
    Elf64_Shdr *shdr_cp = malloc(sizeof(Elf64_Shdr) * bInfo->elf_shdr_num);
    memcpy(shdr_cp, (uint8_t *)bInfo->elf_shdr_addr,
           bInfo->elf_shdr_num * sizeof(Elf64_Shdr));

    for (uint32_t i = 0; i < bInfo->elf_shdr_num; i++)
    {
        shdr_cp[i].sh_addr += 0xffffffff80000000;

        if ((shdr_cp[i].sh_type == SHT_SYMTAB) || (shdr_cp[i].sh_type == SHT_STRTAB))
        {
            //Copy all shdr's into local memory too, and update addresses appropriately
            void *cur_shdr_content = malloc(shdr_cp[i].sh_size);
            memcpy(cur_shdr_content, (void *)shdr_cp[i].sh_addr, shdr_cp[i].sh_size);
            shdr_cp[i].sh_addr = (uint64_t)cur_shdr_content;
        }
    }

    for (uint32_t i = 0; i < bInfo->elf_shdr_num; i++)
    {
        if (shdr_cp[i].sh_type == SHT_SYMTAB)
        {
            if (shdr_cp[i].sh_entsize < sizeof(Elf64_Sym) ||
                shdr_cp[i].sh_link >= bInfo->elf_shdr_num)
                continue;

            Elf64_Sym *sym = (Elf64_Sym *)shdr_cp[i].sh_addr;
            Elf64_Shdr *strtab = &shdr_cp[shdr_cp[i].sh_link];

            for (uint32_t j = 0; j < shdr_cp[i].sh_size / shdr_cp[i].sh_entsize;
                 j++)
            {
                if (ELF64_ST_TYPE(sym[j].st_info) == STT_FUNC)
                {
                    if (!Elf64_StringValid(strtab, sym[j].st_name))
                        continue;
                    symboldb_add(strtab, &shdr_cp[i], &sym[j]);
                }
            }
        }
    }

    return 0;
}

void *elf_resolvefunction(const char *name)
{

    if (name == NULL)
        return NULL;

    Elf64_Shdr *m_hdr = NULL;
    Elf64_Sym *m_sym = NULL;

    if (symboldb_findfunc(name, &m_hdr, &m_sym) == 0)
    {
        return (void *)m_sym->st_value;
    }

    return NULL;
}

int elf_load(void *elf, size_t elf_len, int (**entry_point)())
{

    if (elf == NULL)
        return -1;

    if (entry_point == NULL)
        return -1;

    *entry_point = NULL;

    if (elf_len == 0 || elf_len < sizeof(Elf64_Ehdr))
        return -1;

    bool reloading = false;

    Elf64_Ehdr *hdr = elf;
    for (int i = 0; i < loaded_modules_idx; i++)
        if (loaded_modules[i] == (uintptr_t)elf)
        {
            reloading = true;
            break;
        }

    if (!reloading &&
        loaded_modules_idx >= (int)(sizeof(loaded_modules) / sizeof(loaded_modules[0])))
        return -1;

    // Verify the header and section table.
    if (!elf_header_valid(hdr, ET_REL))
        return -1;
    if (!Elf64_SectionTableValid(hdr, elf_len))
        return -1;

    Elf64_Shdr *shdr_root = (Elf64_Shdr *)((uint8_t *)hdr + hdr->e_shoff);
    uint32_t shnum = hdr->e_shnum;

    // Validate every section and every index/offset before mutating the image.
    for (uint32_t i = 0; i < shnum; i++)
    {
        Elf64_Shdr *shdr = &shdr_root[i];

        if (shdr->sh_link >= shnum)
            return -1;

        if (shdr->sh_type == SHT_NOBITS)
        {
            if (!reloading && shdr->sh_offset > elf_len)
                return -1;
        }
        else
        {
            if (!Elf64_RangeValid(elf_len, shdr->sh_offset, shdr->sh_size))
                return -1;
        }

        if (shdr->sh_type == SHT_SYMTAB)
        {
            if (shdr->sh_entsize < sizeof(Elf64_Sym))
                return -1;
            if (shdr->sh_size % shdr->sh_entsize != 0)
                return -1;
            if (shdr_root[shdr->sh_link].sh_type != SHT_STRTAB)
                return -1;
        }
        else if (shdr->sh_type == SHT_REL || shdr->sh_type == SHT_RELA)
        {
            uint64_t min_entsize =
                (shdr->sh_type == SHT_REL) ? sizeof(Elf64_Rel) : sizeof(Elf64_Rela);
            if (shdr->sh_entsize < min_entsize)
                return -1;
            if (shdr->sh_size % shdr->sh_entsize != 0)
                return -1;
            if (shdr->sh_info >= shnum)
                return -1;
            if (shdr_root[shdr->sh_link].sh_type != SHT_SYMTAB)
                return -1;
        }

        if (shdr->sh_addralign > 1 &&
            (shdr->sh_addralign & (shdr->sh_addralign - 1)) != 0)
            return -1;
    }

    for (uint32_t i = 0; i < shnum; i++)
    {
        Elf64_Shdr *shdr = &shdr_root[i];

        if ((shdr->sh_type == SHT_STRTAB) || (shdr->sh_type == SHT_PROGBITS))
        {
            shdr->sh_addr = (uintptr_t)hdr + shdr->sh_offset;
            // PROGBITS run/read in place, so an ALLOC section that vectorized code
            // accesses with ALIGNED moves must land at its required alignment. The
            // 64-aligned blob base (load_script.c) + the linker's sh_addralign-aligned
            // file offsets make this hold; assert it so a toolchain change that breaks
            // the assumption fails loudly here instead of as a stray #GP at runtime.
            if ((shdr->sh_flags & SHF_ALLOC) && shdr->sh_addralign > 1 &&
                (shdr->sh_addr & (shdr->sh_addralign - 1)) != 0)
                PANIC("Module ALLOC section is under-aligned for its sh_addralign.");
        }
    }

    int (*module_entry)() = NULL;

    if (reloading)
    {
        for (uint32_t i = 0; i < shnum; i++)
        {
            Elf64_Shdr *shdr = &shdr_root[i];
            if (shdr->sh_type == SHT_SYMTAB)
            {
                if (shdr->sh_entsize < sizeof(Elf64_Sym))
                    return -1;
                if (shdr->sh_link >= shnum)
                    return -1;

                Elf64_Shdr *strtab = &shdr_root[shdr->sh_link];
                if (strtab->sh_type != SHT_STRTAB || strtab->sh_addr == 0)
                    return -1;

                uint64_t sym_count = Elf64_SymCount(shdr);
                for (uint64_t j = 0; j < sym_count; j++)
                {
                    Elf64_Sym *sym = (Elf64_Sym *)(shdr->sh_addr +
                                                   shdr->sh_entsize * j);
                    if (!Elf64_SymbolValid(hdr, strtab, sym))
                        return -1;

                    if ((sym->st_shndx == SHN_ABS) ||
                        (sym->st_shndx == SHN_UNDEF))
                        continue;

                    if (ELF64_ST_TYPE(sym->st_info) == STT_FUNC)
                    {
                        if (Elf64_StringEquals(strtab, sym->st_name,
                                               "module_init"))
                            module_entry = (int (*)())sym->st_value;
                    }
                }
            }
        }

        if (module_entry == NULL)
            return -1;

        *entry_point = module_entry;
        return 0;
    }

    // allocate SHT_NOBITS and SHF_ALLOC sections
    for (uint32_t i = 0; i < shnum; i++)
    {
        Elf64_Shdr *shdr = &shdr_root[i];
        if (shdr->sh_type == SHT_NOBITS)
        {
            if (shdr->sh_size == 0)
                continue;

            if (shdr->sh_flags & SHF_ALLOC)
            {
                // Allocate and clear memory, honouring the section's alignment.
                // Vectorized module code (the SSE flonum runtime, the TrueType
                // rasterizer) emits ALIGNED loads/stores (movaps) against
                // higher-aligned .bss globals; malloc only guarantees a small
                // alignment, so over-allocate and round the base up to sh_addralign
                // (the loaded module is never freed, so the slack is not reclaimed --
                // same as the rest of in-place loading). PROGBITS .rodata is already
                // aligned: the blob base is 64-aligned (see load_script.c) and the
                // linker aligns each section's file offset to sh_addralign.
                uint64_t align = shdr->sh_addralign ? shdr->sh_addralign : 1;
                if (shdr->sh_size > (uint64_t)((size_t)-1) - align)
                    return -1;

                void *raw = malloc((size_t)shdr->sh_size + (size_t)align);
                if (raw == NULL)
                    return -1;
                void *mem = (void *)(((uintptr_t)raw + (align - 1)) & ~(uintptr_t)(align - 1));

                memset(mem, 0, (size_t)shdr->sh_size);
                shdr->sh_offset = (uint64_t)mem - (uint64_t)hdr;
                shdr->sh_addr = (uint64_t)mem;
            }
        }
        else if (shdr->sh_type == SHT_SYMTAB)
        {
            if (shdr->sh_entsize < sizeof(Elf64_Sym))
                return -1;
            if (shdr->sh_link >= shnum)
                return -1;

            Elf64_Shdr *strtab = &shdr_root[shdr->sh_link];
            if (strtab->sh_type != SHT_STRTAB || strtab->sh_addr == 0)
                return -1;

            shdr->sh_addr = (uintptr_t)hdr + shdr->sh_offset;

            uint64_t sym_count = Elf64_SymCount(shdr);
            for (uint64_t j = 0; j < sym_count; j++)
            {
                Elf64_Sym *sym = (Elf64_Sym *)(shdr->sh_addr +
                                               shdr->sh_entsize * j);
                if (!Elf64_SymbolValid(hdr, strtab, sym))
                    return -1;

                if ((sym->st_shndx == SHN_ABS) || (sym->st_shndx == SHN_UNDEF))
                    continue;

                Elf64_Shdr *sec_shdr = &shdr_root[sym->st_shndx];

                if (ELF64_ST_TYPE(sym->st_info) == STT_FUNC)
                {
                    sym->st_value += sec_shdr->sh_addr;

                    if (Elf64_StringEquals(strtab, sym->st_name, "module_init"))
                    {
                        module_entry = (int (*)())sym->st_value;
                    }
                    else if (ELF64_ST_VISIBILITY(sym->st_other) !=
                                 STV_HIDDEN &&
                             ELF64_ST_BIND(sym->st_info) != STB_LOCAL) // Don't add hidden symbols
                    {
                        if (symboldb_add(strtab, shdr, sym) != 0)
                            return -1;
                    }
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
    }

    // perform relocations for remaining symbols
    for (uint64_t i = 0; i < shnum; i++)
    {
        Elf64_Shdr *shdr = &shdr_root[i];

        if (shdr->sh_type == SHT_REL)
        {
            if (shdr->sh_entsize < sizeof(Elf64_Rel))
                return -1;
            if (shdr->sh_link >= shnum || shdr->sh_info >= shnum)
                return -1;
            if (!Elf64_RangeValid(elf_len, shdr->sh_offset, shdr->sh_size))
                return -1;

            Elf64_Shdr *target_shdr = &shdr_root[shdr->sh_link];
            Elf64_Shdr *dest_shdr = &shdr_root[shdr->sh_info];
            if (target_shdr->sh_type != SHT_SYMTAB)
                return -1;

            uint64_t rel_count = shdr->sh_size / shdr->sh_entsize;
            for (uint64_t j = 0; j < rel_count; j++)
            {
                Elf64_Rel *rel =
                    (Elf64_Rel *)((uint8_t *)hdr + shdr->sh_offset +
                                  shdr->sh_entsize * j);

                // Do relocation
                if (Elf64_PerformRelocation(hdr, elf_len, rel->r_offset,
                                            rel->r_info, 0, target_shdr,
                                            dest_shdr))
                    return -1;
            }
        }
        else if (shdr->sh_type == SHT_RELA)
        {
            if (shdr->sh_entsize < sizeof(Elf64_Rela))
                return -1;
            if (shdr->sh_link >= shnum || shdr->sh_info >= shnum)
                return -1;
            if (!Elf64_RangeValid(elf_len, shdr->sh_offset, shdr->sh_size))
                return -1;

            Elf64_Shdr *sym_shdr = &shdr_root[shdr->sh_link];
            Elf64_Shdr *sec_shdr = &shdr_root[shdr->sh_info];
            if (sym_shdr->sh_type != SHT_SYMTAB)
                return -1;

            uint64_t rel_count = shdr->sh_size / shdr->sh_entsize;
            for (uint64_t j = 0; j < rel_count; j++)
            {
                Elf64_Rela *rel =
                    (Elf64_Rela *)((uint8_t *)hdr + shdr->sh_offset +
                                   shdr->sh_entsize * j);

                // Do relocation
                if (Elf64_PerformRelocation(hdr, elf_len, rel->r_offset,
                                            rel->r_info, rel->r_addend,
                                            sym_shdr, sec_shdr))
                    return -1;
            }
        }
    }

    if (module_entry == NULL)
        return -1;

    loaded_modules[loaded_modules_idx++] = (uintptr_t)elf;
    *entry_point = module_entry;

    return 0;
}
