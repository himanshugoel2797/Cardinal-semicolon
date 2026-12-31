// Copyright (c) 2026 Himanshu Goel
// MIT License
//
// Small image linker for the TinyCC-built kernel. See tinycc_kernel_image.h.

#include "tinycc_kernel_image.h"

#define KERNEL_VADDR 0xFFFFFFFF80000000ULL
#define BOOT_BASE 0x100000ULL
#define BOOT_ENTRY 0x10002EULL
#define BOOT_MEMSZ 0x45000ULL
#define BOOT_PATCH_OFF 0x18CUL
#define TRAMP_BASE 0xF000ULL
#define TRAMP_STACK_BASE 0x10000ULL
#define TRAMP_STACK_SIZE 0x7000ULL
#define TRAMP_STACK_PATCH_OFF 0x4EUL
#define TRAMP_BOOT_PATCH_OFF 0x58UL

static void ki_wr16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void ki_wr32(uint8_t *p, uint32_t v)
{
    for (int i = 0; i < 4; i++)
        p[i] = (uint8_t)(v >> (8 * i));
}

static void ki_wr64(uint8_t *p, uint64_t v)
{
    for (int i = 0; i < 8; i++)
        p[i] = (uint8_t)(v >> (8 * i));
}

static uint64_t ki_align_up(uint64_t v, uint64_t a)
{
    return (v + a - 1) & ~(a - 1);
}

static uint32_t ki_shname(const char *shstr, const char *name)
{
    for (uint32_t i = 0; i < 128; i++) {
        if (strcmp(shstr + i, name) == 0)
            return i;
    }
    return 0;
}

static int ki_is_weak(const char *nm)
{
    static const char *const weak[] = {
        "atoi", "debug_handle_trap", "free", "gmtime", "gmtime_r", "itoa",
        "ltoa", "malloc", "memcmp", "memcpy", "memmove", "memset", "print_str",
        "realloc", "set_trap_str", "strchr", "strcmp", "strftime", "strlen",
        "strncat", "strncmp", "strncpy", "strnlen", "strrchr", "strstr"
    };
    for (unsigned i = 0; i < sizeof(weak) / sizeof(weak[0]); i++)
        if (strcmp(nm, weak[i]) == 0)
            return 1;
    return 0;
}

static void ki_phdr(uint8_t *p, uint32_t type, uint32_t flags, uint64_t off,
                    uint64_t vaddr, uint64_t paddr, uint64_t filesz,
                    uint64_t memsz, uint64_t align)
{
    ki_wr32(p + 0, type);
    ki_wr32(p + 4, flags);
    ki_wr64(p + 8, off);
    ki_wr64(p + 16, vaddr);
    ki_wr64(p + 24, paddr);
    ki_wr64(p + 32, filesz);
    ki_wr64(p + 40, memsz);
    ki_wr64(p + 48, align);
}

static void ki_shdr(uint8_t *p, uint32_t name, uint32_t type, uint64_t flags,
                    uint64_t addr, uint64_t off, uint64_t size,
                    uint64_t align, uint32_t link, uint32_t info,
                    uint64_t entsize)
{
    ki_wr32(p + 0, name);
    ki_wr32(p + 4, type);
    ki_wr64(p + 8, flags);
    ki_wr64(p + 16, addr);
    ki_wr64(p + 24, off);
    ki_wr64(p + 32, size);
    ki_wr32(p + 40, link);
    ki_wr32(p + 44, info);
    ki_wr64(p + 48, align);
    ki_wr64(p + 56, entsize);
}

int tinycc_kernel_image_build(const tinycc_result_t *res,
                              const uint8_t *boot_blob, size_t boot_len,
                              const uint8_t *tramp_blob, size_t tramp_len,
                              uint8_t **out, size_t *out_len,
                              tinycc_kernel_image_info_t *info)
{
    if (res == NULL || boot_blob == NULL || tramp_blob == NULL ||
        out == NULL || out_len == NULL || info == NULL)
        return -1;
    if (boot_len < BOOT_PATCH_OFF + 4 || tramp_len < TRAMP_BOOT_PATCH_OFF + 4)
        return -1;
    if (!(boot_blob[BOOT_PATCH_OFF - 3] == 0x48 &&
          boot_blob[BOOT_PATCH_OFF - 2] == 0xC7 &&
          boot_blob[BOOT_PATCH_OFF - 1] == 0xC0))
        return -1;
    if (!(tramp_blob[TRAMP_STACK_PATCH_OFF - 4] == 0x48 &&
          tramp_blob[TRAMP_STACK_PATCH_OFF - 3] == 0x8B &&
          tramp_blob[TRAMP_STACK_PATCH_OFF - 2] == 0x24 &&
          tramp_blob[TRAMP_STACK_PATCH_OFF - 1] == 0x25))
        return -1;
    if (!(tramp_blob[TRAMP_BOOT_PATCH_OFF - 3] == 0x48 &&
          tramp_blob[TRAMP_BOOT_PATCH_OFF - 2] == 0x81 &&
          tramp_blob[TRAMP_BOOT_PATCH_OFF - 1] == 0xC0))
        return -1;

    uint64_t main_addr = 0, tramp_stack_addr = 0, smp_boot_addr = 0;
    uint64_t end_addr = 0, end_size = 0;
    int kind = 0;
    if (tinycc_find_symbol(res, "main", &main_addr, NULL, NULL) != 0 ||
        tinycc_find_symbol(res, "tramp_stack", &tramp_stack_addr, NULL, NULL) != 0 ||
        tinycc_find_symbol(res, "smp_bootstrap", &smp_boot_addr, NULL, NULL) != 0 ||
        tinycc_find_symbol(res, "tinycc_kernel_end_phys", &end_addr, &end_size, &kind) != 0)
        return -1;
    if (end_addr < res->data_addr || end_addr + 8 > res->data_addr + res->data_len)
        return -1;

    uint64_t kernel_end_phys = res->bss_addr + res->bss_len - KERNEL_VADDR;

    // Copy and patch the data segment (the kernel_end_phys sentinel lives in
    // .data so it is present in the file).
    uint8_t *data = (uint8_t *)malloc(res->data_len ? res->data_len : 1);
    if (data == NULL)
        return -1;
    if (res->data_len)
        memcpy(data, res->data, res->data_len);
    ki_wr64(data + (end_addr - res->data_addr), kernel_end_phys);

    // Build .strtab / .symtab from TinyCC's result symbols.
    size_t strtab_cap = 64 + res->nsyms * 64;
    char *strtab = (char *)malloc(strtab_cap);
    if (strtab == NULL) {
        free(data);
        return -1;
    }
    memset(strtab, 0, strtab_cap);
    size_t strtab_len = 1;
    size_t sym_count = res->nsyms + 1;
    uint8_t *symtab = (uint8_t *)malloc(sym_count * 24);
    if (symtab == NULL) {
        free(strtab);
        free(data);
        return -1;
    }
    memset(symtab, 0, sym_count * 24);
    for (size_t i = 0; i < res->nsyms; i++) {
        const char *nm = res->sym_names[i];
        size_t nl = strlen(nm);
        if (strtab_len + nl + 1 > strtab_cap) {
            free(symtab);
            free(strtab);
            free(data);
            return -1;
        }
        memcpy(strtab + strtab_len, nm, nl + 1);
        uint8_t *e = symtab + (i + 1) * 24;
        ki_wr32(e + 0, (uint32_t)strtab_len);
        uint8_t type = res->syms[i].kind == 1 ? 2 : 1;
        e[4] = (uint8_t)(((ki_is_weak(nm) ? 2 : 1) << 4) | type);
        e[5] = 0;
        uint16_t shndx = 5;
        if (res->syms[i].kind != 1) {
            shndx = (res->syms[i].addr >= res->bss_addr &&
                     res->syms[i].addr < res->bss_addr + res->bss_len) ? 7 : 6;
        }
        ki_wr16(e + 6, shndx);
        ki_wr64(e + 8, res->syms[i].addr);
        ki_wr64(e + 16, res->syms[i].size);
        strtab_len += nl + 1;
    }
    size_t symtab_len = sym_count * 24;

    // Patch boot/trampoline blobs.
    uint8_t *boot = (uint8_t *)malloc(boot_len);
    uint8_t *tramp = (uint8_t *)malloc(tramp_len);
    if (boot == NULL || tramp == NULL) {
        free(boot); free(tramp); free(symtab); free(strtab); free(data);
        return -1;
    }
    memcpy(boot, boot_blob, boot_len);
    memcpy(tramp, tramp_blob, tramp_len);
    ki_wr32(boot + BOOT_PATCH_OFF, (uint32_t)main_addr);
    ki_wr32(tramp + TRAMP_STACK_PATCH_OFF, (uint32_t)tramp_stack_addr);
    ki_wr32(tramp + TRAMP_BOOT_PATCH_OFF, (uint32_t)smp_boot_addr);

    const char shstr[] = "\0.multiboot\0.bootstrap_stack\0.trampoline_code\0"
                         ".trampoline_stack\0.text\0.data\0.bss\0.symtab\0"
                         ".strtab\0.shstrtab\0";
    size_t shstr_len = sizeof(shstr) - 1;

    uint64_t boot_off = 0x1000;
    uint64_t tramp_off = ki_align_up(boot_off + boot_len, 16);
    uint64_t tstack_off = ki_align_up(tramp_off + tramp_len, 16);
    uint64_t text_off = ki_align_up(tstack_off + TRAMP_STACK_SIZE, 16);
    uint64_t data_off = ki_align_up(text_off + res->text_len, 16);
    uint64_t bss_off = ki_align_up(data_off + res->data_len, 0x1000);
    uint64_t strtab_off = bss_off;
    uint64_t symtab_off = ki_align_up(strtab_off + strtab_len, 8);
    uint64_t shstr_off = symtab_off + symtab_len;
    uint64_t shoff = ki_align_up(shstr_off + shstr_len, 8);
    size_t total = (size_t)(shoff + 11 * 64);
    uint8_t *img = (uint8_t *)malloc(total);
    if (img == NULL) {
        free(boot); free(tramp); free(symtab); free(strtab); free(data);
        return -1;
    }
    memset(img, 0, total);

    img[0] = 0x7F; img[1] = 'E'; img[2] = 'L'; img[3] = 'F';
    img[4] = 2; img[5] = 1; img[6] = 1;
    ki_wr16(img + 16, 2);  // ET_EXEC
    ki_wr16(img + 18, 62); // EM_X86_64
    ki_wr32(img + 20, 1);
    ki_wr64(img + 24, BOOT_ENTRY);
    ki_wr64(img + 32, 64); // e_phoff
    ki_wr64(img + 40, shoff);
    ki_wr16(img + 52, 64);
    ki_wr16(img + 54, 56);
    ki_wr16(img + 56, 6);
    ki_wr16(img + 58, 64);
    ki_wr16(img + 60, 11);
    ki_wr16(img + 62, 10);

    uint8_t *ph = img + 64;
    ki_phdr(ph + 0 * 56, 1, 7, boot_off, BOOT_BASE, BOOT_BASE,
            boot_len, BOOT_MEMSZ, 0x1000);
    ki_phdr(ph + 1 * 56, 1, 7, tramp_off, TRAMP_BASE, TRAMP_BASE,
            tramp_len, tramp_len, 8);
    ki_phdr(ph + 2 * 56, 1, 7, tstack_off, TRAMP_STACK_BASE, TRAMP_STACK_BASE,
            TRAMP_STACK_SIZE, TRAMP_STACK_SIZE, 1);
    ki_phdr(ph + 3 * 56, 1, 7, text_off, res->text_addr,
            res->text_addr - KERNEL_VADDR, res->text_len, res->text_len, 16);
    ki_phdr(ph + 4 * 56, 1, 7, data_off, res->data_addr,
            res->data_addr - KERNEL_VADDR, res->data_len, res->data_len, 16);
    ki_phdr(ph + 5 * 56, 1, 7, bss_off, res->bss_addr,
            res->bss_addr - KERNEL_VADDR, 0, res->bss_len, 0x1000);

    memcpy(img + boot_off, boot, boot_len);
    memcpy(img + tramp_off, tramp, tramp_len);
    // .trampoline_stack is zero-filled.
    memcpy(img + text_off, res->text, res->text_len);
    memcpy(img + data_off, data, res->data_len);
    memcpy(img + strtab_off, strtab, strtab_len);
    memcpy(img + symtab_off, symtab, symtab_len);
    memcpy(img + shstr_off, shstr, shstr_len);

    uint8_t *sh = img + shoff;
    ki_shdr(sh + 1 * 64, ki_shname(shstr, ".multiboot"), 1, 6,
            BOOT_BASE, boot_off, boot_len, 1, 0, 0, 0);
    ki_shdr(sh + 2 * 64, ki_shname(shstr, ".bootstrap_stack"), 8, 3,
            BOOT_BASE + 0x1000, boot_off + boot_len, 0x44000, 0x1000, 0, 0, 0);
    ki_shdr(sh + 3 * 64, ki_shname(shstr, ".trampoline_code"), 1, 6,
            TRAMP_BASE, tramp_off, tramp_len, 8, 0, 0, 0);
    ki_shdr(sh + 4 * 64, ki_shname(shstr, ".trampoline_stack"), 1, 6,
            TRAMP_STACK_BASE, tstack_off, TRAMP_STACK_SIZE, 1, 0, 0, 0);
    ki_shdr(sh + 5 * 64, ki_shname(shstr, ".text"), 1, 7,
            res->text_addr, text_off, res->text_len, 16, 0, 0, 0);
    ki_shdr(sh + 6 * 64, ki_shname(shstr, ".data"), 1, 3,
            res->data_addr, data_off, res->data_len, 16, 0, 0, 0);
    ki_shdr(sh + 7 * 64, ki_shname(shstr, ".bss"), 8, 3,
            res->bss_addr, bss_off, res->bss_len, 0x1000, 0, 0, 0);
    ki_shdr(sh + 8 * 64, ki_shname(shstr, ".symtab"), 2, 0,
            0, symtab_off, symtab_len, 8, 9, 1, 24);
    ki_shdr(sh + 9 * 64, ki_shname(shstr, ".strtab"), 3, 0,
            0, strtab_off, strtab_len, 1, 0, 0, 0);
    ki_shdr(sh + 10 * 64, ki_shname(shstr, ".shstrtab"), 3, 0,
            0, shstr_off, shstr_len, 1, 0, 0, 0);

    info->entry = BOOT_ENTRY;
    info->kernel_end_phys = kernel_end_phys;
    info->main_addr = main_addr;
    info->tramp_stack_addr = tramp_stack_addr;
    info->smp_bootstrap_addr = smp_boot_addr;
    info->text_addr = res->text_addr;
    info->text_len = res->text_len;
    info->data_addr = res->data_addr;
    info->data_len = res->data_len;
    info->bss_addr = res->bss_addr;
    info->bss_len = res->bss_len;
    *out = img;
    *out_len = total;

    free(boot);
    free(tramp);
    free(symtab);
    free(strtab);
    free(data);
    return 0;
}
