#include "symbol_db.h"
#include <hash.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <types.h>

#define MAX_SYMBOL_CNT (65413)

#define TO_SYM(x) ((Elf64_Sym *)(symbol_e_offsets[x]))
#define TO_HDR(x) ((Elf64_Shdr *)(symbol_hdr_offsets[x]))
#define TO_STRTAB(x) ((Elf64_Shdr *)(symbol_strhdr_offsets[x]))

#define TO_OFF(x) ((uintptr_t)x)

static uint64_t *symbol_e_offsets = NULL;
static uint64_t *symbol_hdr_offsets = NULL;
static uint64_t *symbol_strhdr_offsets = NULL;
static uint32_t symbol_cnt = 0;

static bool symboldb_name_length(const Elf64_Shdr *strhdr,
                                 const Elf64_Sym *sym, size_t *out_len)
{
    if (strhdr == NULL || sym == NULL || out_len == NULL ||
        strhdr->sh_addr == 0)
        return false;
    if (sym->st_name >= strhdr->sh_size)
        return false;

    const char *name = (const char *)strhdr->sh_addr + sym->st_name;
    size_t max_len = (size_t)(strhdr->sh_size - sym->st_name);
    for (size_t i = 0; i < max_len; i++)
    {
        if (name[i] == '\0')
        {
            *out_len = i;
            return true;
        }
    }
    return false;
}

static bool symboldb_name_valid(const Elf64_Shdr *strhdr, const Elf64_Sym *sym)
{
    size_t len = 0;
    return symboldb_name_length(strhdr, sym, &len);
}

static bool symboldb_names_equal(const Elf64_Shdr *strhdr_a,
                                 const Elf64_Sym *sym_a,
                                 const Elf64_Shdr *strhdr_b,
                                 const Elf64_Sym *sym_b)
{
    size_t len_a = 0;
    size_t len_b = 0;
    if (!symboldb_name_length(strhdr_a, sym_a, &len_a) ||
        !symboldb_name_length(strhdr_b, sym_b, &len_b))
        return false;
    if (len_a != len_b)
        return false;

    const char *a = (const char *)strhdr_a->sh_addr + sym_a->st_name;
    const char *b = (const char *)strhdr_b->sh_addr + sym_b->st_name;
    return strncmp(a, b, len_a) == 0;
}

static bool symboldb_name_matches_cstr(const Elf64_Shdr *strhdr,
                                       const Elf64_Sym *sym, const char *str)
{
    size_t name_len = 0;
    if (str == NULL || !symboldb_name_length(strhdr, sym, &name_len))
        return false;

    const char *name = (const char *)strhdr->sh_addr + sym->st_name;
    size_t str_len = strlen(str);
    return name_len == str_len && strncmp(name, str, name_len) == 0;
}

void symboldb_init()
{
    symbol_e_offsets = malloc(MAX_SYMBOL_CNT * sizeof(uint64_t));
    symbol_hdr_offsets = malloc(MAX_SYMBOL_CNT * sizeof(uint64_t));
    symbol_strhdr_offsets = malloc(MAX_SYMBOL_CNT * sizeof(uint64_t));

    char buf[10];
    DEBUG_PRINT("[Kernel] Symboldb_e_offsets: ");
    DEBUG_PRINT(itoa((int)(int64_t)symbol_e_offsets, buf, 16));
    DEBUG_PRINT("\r\n");
    DEBUG_PRINT("[Kernel] Symboldb_hdr_offsets: ");
    DEBUG_PRINT(itoa((int)(int64_t)symbol_hdr_offsets, buf, 16));
    DEBUG_PRINT("\r\n");
    DEBUG_PRINT("[Kernel] Symboldb_strhdr_offsets: ");
    DEBUG_PRINT(itoa((int)(int64_t)symbol_strhdr_offsets, buf, 16));
    DEBUG_PRINT("\r\n");

    memset(symbol_e_offsets, 0, MAX_SYMBOL_CNT * sizeof(uint64_t));
    memset(symbol_hdr_offsets, 0, MAX_SYMBOL_CNT * sizeof(uint64_t));
    memset(symbol_strhdr_offsets, 0, MAX_SYMBOL_CNT * sizeof(uint64_t));
}

static NO_UBSAN uint32_t murmur3_32(const char *key, size_t len, uint32_t seed)
{
    uint32_t h = seed;
    const char *key_cp = key;
    if (len > 3)
    {
        const uint32_t *key_x4 = (const uint32_t *)key;
        size_t i = len >> 2;
        do
        {
            uint32_t k = *key_x4++;
            k *= 0xcc9e2d51;
            k = (k << 15) | (k >> 17);
            k *= 0x1b873593;
            h ^= k;
            h = (h << 13) | (h >> 19);
            h = (h * 5) + 0xe6546b64;
        } while (--i);
        key = (const char *)key_x4;
    }
    if (len & 3)
    {
        size_t i = len & 3;
        uint32_t k = 0;
        key = &key[i - 1];
        do
        {
            k <<= 8;
            k |= *key--;
        } while (--i);
        k *= 0xcc9e2d51;
        k = (k << 15) | (k >> 17);
        k *= 0x1b873593;
        h ^= k;
    }
    h ^= len;
    h ^= h >> 16;
    h *= 0x85ebca6b;
    h ^= h >> 13;
    h *= 0xc2b2ae35;
    h ^= h >> 16;

    /*{
        char tmp[10];
        DEBUG_PRINT("Murmur hash Value of ");
        DEBUG_PRINT(key_cp);
        DEBUG_PRINT(" : ");
        DEBUG_PRINT(itoa(h % MAX_SYMBOL_CNT, tmp, 16));
        DEBUG_PRINT("\r\n");
    }*/
    return h;
}

static int symboldb_addentry(uint32_t idx, Elf64_Shdr *strhdr, Elf64_Shdr *hdr,
                             Elf64_Sym *sym)
{
    if (!symboldb_name_valid(strhdr, sym))
        return -1;

    if (symbol_e_offsets[idx] == 0)
    {
        // insert the entry
        symbol_e_offsets[idx] = TO_OFF(sym);
        symbol_hdr_offsets[idx] = TO_OFF(hdr);
        symbol_strhdr_offsets[idx] = TO_OFF(strhdr);

#ifdef DEBUG_SYMBOLDB_VERBOSE_HIGH
        char *orig_sym_str = (char *)strhdr->sh_addr + sym->st_name;
        DEBUG_PRINT("Add new symbol: ");
        DEBUG_PRINT(orig_sym_str);
        DEBUG_PRINT("\r\n");
#endif
        return 0;
    }
    else
    {
        // Check if the entry is the same name and weak
        Elf64_Shdr *n_strtab = TO_STRTAB(idx);
        Elf64_Sym *n_sym = TO_SYM(idx);

        if (!symboldb_names_equal(strhdr, sym, n_strtab, n_sym))
            return -1;

        // check if symbol is weak and replace if so
        // TODO: maybe also override the previous entry with a jump to the new one
        if (ELF64_ST_BIND(n_sym->st_info) == STB_WEAK)
        {
#ifdef DEBUG_SYMBOLDB_VERBOSE_HIGH
            char *orig_sym_str = (char *)strhdr->sh_addr + sym->st_name;
            DEBUG_PRINT("Override WEAK symbol: ");
            DEBUG_PRINT(orig_sym_str);
            DEBUG_PRINT("\r\n");
#endif
            symbol_e_offsets[idx] = TO_OFF(sym);
            symbol_hdr_offsets[idx] = TO_OFF(hdr);
            symbol_strhdr_offsets[idx] = TO_OFF(strhdr);
            return 0;
        }

        return -1;
    }

    return -1;
}

static int symboldb_entrymatch(uint32_t idx, Elf64_Shdr *strhdr,
                               Elf64_Shdr *hdr, Elf64_Sym *sym,
                               Elf64_Shdr **r_hdr, Elf64_Sym **r_sym)
{
    if (symbol_e_offsets[idx] == 0)
        return -1;

    (void)hdr;

    Elf64_Shdr *n_shdr = TO_HDR(idx);
    Elf64_Shdr *n_strtab = TO_STRTAB(idx);
    Elf64_Sym *n_sym = TO_SYM(idx);

    if (symboldb_names_equal(strhdr, sym, n_strtab, n_sym))
    {
        *r_hdr = n_shdr;
        *r_sym = n_sym;
        return 0;
    }

    return -1;
}

int symboldb_add(Elf64_Shdr *strhdr, Elf64_Shdr *hdr, Elf64_Sym *symbol)
{
    // Compute the hash and add it to the table
    // If hash collides, check if the names match and weak symbol, replace it
    // If names dont match, hash the hash and try again
    // If failure, report failure and error out

    if (!symboldb_name_valid(strhdr, symbol))
        return -1;

    if (symbol_cnt >= MAX_SYMBOL_CNT)
        PANIC("[Kernel] CRITICAL ERROR: Out of symbol cache space!");

    // Get the symbol name
    const char *sym_str = (const char *)strhdr->sh_addr + symbol->st_name;
    size_t sym_len = 0;
    symboldb_name_length(strhdr, symbol, &sym_len);

    // hash and modulus table len
    uint32_t s_hash = fnv1a_hash(sym_str, sym_len);
    uint32_t idx = s_hash % MAX_SYMBOL_CNT;

    if (symboldb_addentry(idx, strhdr, hdr, symbol) == 0)
    {
        symbol_cnt++;
        return 0;
    }

    s_hash = murmur3_32(sym_str, sym_len,
                        (uint32_t)(unsigned char)sym_str[0] + (uint32_t)sym_len);

    idx = s_hash % MAX_SYMBOL_CNT;

    if (symboldb_addentry(idx, strhdr, hdr, symbol) == 0)
    {
        symbol_cnt++;
        return 0;
    }

    PANIC("[Kernel] CRITICAL ERROR: Could not store symbol.");
    return 0;
}

int symboldb_findfunc(const char *str, Elf64_Shdr **r_hdr, Elf64_Sym **r_sym)
{
    if (str == NULL)
        return -1;

    if (r_hdr == NULL)
        return -1;

    if (r_sym == NULL)
        return -1;

    size_t str_len = strlen(str);
    uint32_t str_hash = fnv1a_hash(str, str_len);
    uint32_t idx = str_hash % MAX_SYMBOL_CNT;

    if (symbol_e_offsets[idx] != 0)
    {
        Elf64_Shdr *n_shdr = TO_HDR(idx);
        Elf64_Shdr *n_strtab = TO_STRTAB(idx);
        Elf64_Sym *n_sym = TO_SYM(idx);

        if (symboldb_name_matches_cstr(n_strtab, n_sym, str))
        {
            *r_hdr = n_shdr;
            *r_sym = n_sym;
            return 0;
        }
    }

    str_hash = murmur3_32(str, str_len,
                          (uint32_t)(unsigned char)str[0] + (uint32_t)str_len);
    idx = str_hash % MAX_SYMBOL_CNT;

    if (symbol_e_offsets[idx] != 0)
    {
        Elf64_Shdr *n_shdr = TO_HDR(idx);
        Elf64_Shdr *n_strtab = TO_STRTAB(idx);
        Elf64_Sym *n_sym = TO_SYM(idx);

        if (symboldb_name_matches_cstr(n_strtab, n_sym, str))
        {
            *r_hdr = n_shdr;
            *r_sym = n_sym;
            return 0;
        }
    }

    return -1;
}

int symboldb_findmatch(Elf64_Shdr *strhdr, Elf64_Shdr *hdr, Elf64_Sym *sym,
                       Elf64_Shdr **r_hdr, Elf64_Sym **r_sym)
{
    // compute the hash, check the entry
    // if the name matches, return the result

    if (strhdr == NULL || sym == NULL || r_hdr == NULL || r_sym == NULL)
        return -1;

    if (symbol_cnt == 0)
        return -1;

    if (!symboldb_name_valid(strhdr, sym))
        return -1;

    // Get the symbol name
    const char *sym_str = (const char *)strhdr->sh_addr + sym->st_name;
    size_t sym_len = 0;
    symboldb_name_length(strhdr, sym, &sym_len);

    // hash and modulus table len
    uint32_t s_hash = fnv1a_hash(sym_str, sym_len);
    uint32_t idx = s_hash % MAX_SYMBOL_CNT;

    if (symboldb_entrymatch(idx, strhdr, hdr, sym, r_hdr, r_sym) == 0)
        return 0;

    s_hash = murmur3_32(sym_str, sym_len,
                        (uint32_t)(unsigned char)sym_str[0] + (uint32_t)sym_len);
    idx = s_hash % MAX_SYMBOL_CNT;

    if (symboldb_entrymatch(idx, strhdr, hdr, sym, r_hdr, r_sym) == 0)
        return 0;

    return -1;
}

void symboldb_showcnt()
{
    char tmp[10];
    DEBUG_PRINT("[Kernel] Symbol Count : ");
    DEBUG_PRINT(itoa(symbol_cnt, tmp, 10));
    DEBUG_PRINT("\r\n");
}
