#include "load_script.h"
#include "elf.h"
#include "module_def.h"

#include "initrd.h"
#include <cardinal/module_keys.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <types.h>

static void verify_module_or_panic(ModuleHeader *hdr, size_t len)
{
    if (hdr == NULL || hdr->elf_len == 0 ||
        hdr->elf_len != hdr->uncompressed_len ||
        (size_t)hdr->elf_len != len - sizeof(ModuleHeader))
        PANIC("[Kernel] Invalid module size/header.");
    if (VerifyModuleWithKeys(hdr, len, CARDINAL_KMOD_HMAC_KEY,
                             CARDINAL_SERV_HMAC_KEY) != 0)
        PANIC("[Kernel] Module signature verification failed.");
}

int module_load(char *name)
{
    print_str("[Kernel] Load module:");
    print_str(name);
    print_str("\r\n");

    void *mod_loc = NULL;
    size_t len = 0;
    if (!Initrd_GetFile(name, &mod_loc, &len))
        PANIC("[Kernel] Failed to find module!");

    if (mod_loc == NULL || len < sizeof(ModuleHeader))
        PANIC("[Kernel] Invalid module header.");

    ModuleHeader *hdr = (ModuleHeader *)mod_loc;
    if (hdr->uncompressed_len == 0 ||
        (size_t)hdr->uncompressed_len > len - sizeof(ModuleHeader))
        PANIC("[Kernel] Invalid module size.");
    verify_module_or_panic(hdr, len);

    // elf_load places each section in-place at base + sh_offset and relies on it
    // landing at the alignment the linker assumed -- e.g. .rodata is 16-aligned so
    // optimized (-O2) module code can use 16-byte SSE moves (movaps) against
    // constants there. The initrd only aligns hdr->data to 8 bytes, so a movaps on
    // a "16-aligned" constant #GPs. Copy the ELF to a buffer aligned past any
    // section requirement (64 covers SSE/AVX + cache lines) before loading it.
    enum { MOD_ALIGN = 64 };
    uint8_t *raw = (uint8_t *)malloc((size_t)hdr->uncompressed_len + MOD_ALIGN);
    if (raw == NULL)
        PANIC("[Kernel] module load buffer alloc failed.");
    uint8_t *elf =
        (uint8_t *)(((uintptr_t)raw + (MOD_ALIGN - 1)) & ~(uintptr_t)(MOD_ALIGN - 1));
    memcpy(elf, hdr->data, hdr->uncompressed_len);

    int (*entry_pt)() = NULL;
    if (elf_load(elf, hdr->uncompressed_len, &entry_pt) != 0 || entry_pt == NULL)
        PANIC("[Kernel] Elf load failed.");

    char tmp_entry_addr[20];
    print_str("[Kernel] Loaded at ");
    print_str(ltoa((uint64_t)elf, tmp_entry_addr, 16));
    print_str("\r\n");

    int err = entry_pt();
    return err;
}

void module_user_load(char *name)
{
    print_str("[Kernel] Load user module:");
    print_str(name);
    print_str("\r\n");

    void *mod_loc = NULL;
    size_t len = 0;
    if (!Initrd_GetFile(name, &mod_loc, &len))
        PANIC("[Kernel] Failed to find module!");

    if (mod_loc == NULL || len < sizeof(ModuleHeader))
        PANIC("[Kernel] Invalid module header.");

    // decompress celf's elf section
    ModuleHeader *hdr = (ModuleHeader *)mod_loc;
    if (hdr->uncompressed_len == 0 ||
        (size_t)hdr->uncompressed_len > len - sizeof(ModuleHeader))
        PANIC("[Kernel] Invalid module size.");
    verify_module_or_panic(hdr, len);

    void (*task_startnew_user)(void *, size_t) = (void (*)(void *, size_t))elf_resolvefunction("task_startnew_user");
    if (task_startnew_user == NULL)
        PANIC("[Kernel] Failed to resolve task_startnew_user.");
    task_startnew_user(hdr->data, hdr->uncompressed_len);
}

int script_execute(char *load_script, size_t load_len)
{
    if (load_script == NULL)
        return -1;
    if (load_len > (size_t)((uintptr_t)-1 - (uintptr_t)load_script))
        return -1;

    char name[1024];
    const char *cur = load_script;
    const char *end = load_script + load_len;

    while (cur < end)
    {
        const char *line_end = cur;
        while (line_end < end && *line_end != '\n')
            line_end++;

        const char *content_end = line_end;
        if (content_end > cur && *(content_end - 1) == '\r')
            content_end--;

        size_t line_len = (size_t)(content_end - cur);
        int mode = -1;
        const char *arg = NULL;
        size_t arg_len = 0;

        if (line_len == 0)
        {
            mode = -2; // blank line
        }
        else if (line_len >= 5 && strncmp(cur, "LOAD:", 5) == 0)
        {
            mode = 0;
            arg = cur + 5;
            arg_len = line_len - 5;
        }
        else if (line_len >= 5 && strncmp(cur, "CALL:", 5) == 0)
        {
            mode = 1;
            arg = cur + 5;
            arg_len = line_len - 5;
        }
        else if (line_len >= 5 && strncmp(cur, "USER:", 5) == 0)
        {
            mode = 2;
            arg = cur + 5;
            arg_len = line_len - 5;
        }
        else if (cur[0] == '#')
        {
            mode = -2; // comment
        }
        else
        {
            bool blank = true;
            for (size_t i = 0; i < line_len; i++)
            {
                if (cur[i] != ' ' && cur[i] != '\t')
                {
                    blank = false;
                    break;
                }
            }
            if (blank)
                mode = -2;
        }

        if (mode != -2)
        {
            if (mode == -1)
            {
                arg = cur;
                arg_len = line_len;
            }

            memset(name, 0, sizeof(name));
            size_t copy_len = arg_len;
            if (copy_len >= sizeof(name))
                copy_len = sizeof(name) - 1;
            memcpy(name, arg, copy_len);
            name[copy_len] = '\0';

            if (arg_len >= sizeof(name))
            {
                print_str("[Kernel] Script line too long\r\n");
                return -1;
            }

            if (mode == 0)
            {
                int err = module_load(name);
                if (err != 0)
                {
                    char idx_str[10];
                    print_str("[Kernel] Return value:");
                    print_str(itoa(err, idx_str, 16));
                    print_str("\r\n");
                    PANIC("[Kernel] module_init failed");
                }
            }
            else if (mode == 1)
            {
                print_str("[Kernel] Call function:");
                print_str(name);
                print_str("\r\n");

                int (*entry_pt)() = (int (*)())elf_resolvefunction(name);
                if (entry_pt == NULL)
                    PANIC("[Kernel] Failed to resolve function!");

                int err = entry_pt();
                if (err != 0)
                {
                    char idx_str[10];
                    print_str("[Kernel] Return value:");
                    print_str(itoa(err, idx_str, 16));
                    print_str("\r\n");
                    PANIC("[Kernel] Call failed");
                }
            }
            else if (mode == 2)
            {
                module_user_load(name);
            }
            else if (mode == -1)
            {
                print_str("[Kernel] Name:");
                print_str(name);
                print_str("\r\n");
                PANIC("[Kernel] Unknown Command");
            }
        }

        cur = line_end;
        if (cur < end && *cur == '\n')
            cur++;
    }
    return 0;
}

static int named_script_execute(const char *filename)
{
    char *load_script = NULL;
    size_t load_len = 0;
    if (!Initrd_GetFile(filename, (void **)&load_script, &load_len))
        PANIC("[Kernel] Failed to find script.");

    return script_execute(load_script, load_len);
}

int loadscript_execute()
{
    return named_script_execute("./loadscript.txt");
}

int servicescript_execute()
{
    return named_script_execute("./servicescript.txt");
}

int apscript_execute()
{
    return named_script_execute("./apscript.txt");
}
