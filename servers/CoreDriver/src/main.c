/**
 * Copyright (c) 2018 Himanshu Goel
 *
 * This software is released under the MIT License.
 * https://opensource.org/licenses/MIT
 */

#include <stdint.h>
#include <string.h>
#include <stdlib.h>

#include "SysReg/registry.h"
#include "SysTaskMgr/task.h"
#include "module_lib/module_def.h"
#include <cardinal/module_keys.h>

#include "initrd.h"
#include "elf.h"

void coredriver_register_tests(void);

int module_init()
{

    char *str = NULL;
    size_t str_sz = 0;
    if (!Initrd_GetFile("./devices.txt", (void **)&str, &str_sz))
        return -1;

    //PCI device info
    uint64_t deviceCount = 0;
    if (registry_readkey_uint("HW/PCI", "COUNT", &deviceCount) != CS_OK)
        return -1;

    // Iterate PCI devices in the outer loop and match the first devices.txt
    // rule for each device. This avoids loading one driver twice for the same
    // device when multiple rules match (e.g. vendor/device + class wildcard),
    // and still lets one rule bind multiple distinct devices.
    for (uint64_t idx = 0; idx < deviceCount; idx++)
    {
        char idx_str[10] = "";
        char key_str[256] = "HW/PCI/";
        char *key_idx = strncat(key_str, itoa(idx, idx_str, 16), 255);

        uint64_t dev_class = 0, dev_subclass = 0, dev_progIF = 0;
        uint64_t dev_devID = 0, dev_vendorID = 0, ecam_addr = 0;
        if (registry_readkey_uint(key_idx, "CLASS", &dev_class) != CS_OK ||
            registry_readkey_uint(key_idx, "SUBCLASS", &dev_subclass) != CS_OK ||
            registry_readkey_uint(key_idx, "INTERFACE", &dev_progIF) != CS_OK ||
            registry_readkey_uint(key_idx, "DEVICE_ID", &dev_devID) != CS_OK ||
            registry_readkey_uint(key_idx, "VENDOR_ID", &dev_vendorID) != CS_OK ||
            registry_readkey_uint(key_idx, "ECAM_ADDR", &ecam_addr) != CS_OK)
            continue;

        const char *cursor = str;
        const char *end = str + str_sz;
        bool loaded = false;
        while (cursor < end && !loaded)
        {
            const char *newline = NULL;
            for (const char *p = cursor; p < end; p++)
            {
                if (*p == '\n')
                {
                    newline = p;
                    break;
                }
            }
            size_t line_len = (newline != NULL) ? (size_t)(newline - cursor)
                                                : (size_t)(end - cursor);
            if (line_len >= 512)
                line_len = 511;
            char line[512];
            memcpy(line, cursor, line_len);
            line[line_len] = '\0';
            if (newline == NULL)
                cursor = end;
            else
                cursor = newline + 1;

            char *bar1 = (char *)strchr(line, '|');
            if (bar1 == NULL)
                continue;
            *bar1 = '\0';
            char *exec_str = line;
            const char *vendorID_str = bar1 + 1;
            char *bar2 = (char *)strchr(vendorID_str, '|');
            if (bar2 == NULL)
                continue;
            *bar2 = '\0';
            const char *devID_str = bar2 + 1;
            char *bar3 = (char *)strchr(devID_str, '|');
            if (bar3 == NULL)
                continue;
            *bar3 = '\0';
            const char *class_str = bar3 + 1;
            char *bar4 = (char *)strchr(class_str, '|');
            if (bar4 == NULL)
                continue;
            *bar4 = '\0';
            const char *subclass_str = bar4 + 1;
            char *bar5 = (char *)strchr(subclass_str, '|');
            if (bar5 == NULL)
                continue;
            *bar5 = '\0';
            const char *progif_str = bar5 + 1;

            int vendorID = atoi(vendorID_str, 16);
            int devID = atoi(devID_str, 16);
            int class = atoi(class_str, 16);
            int subclass = atoi(subclass_str, 16);
            int progif = atoi(progif_str, 16);

            bool match = ((class == (int)dev_class) || (class == 0xFFFF)) &&
                         ((subclass == (int)dev_subclass) || (subclass == 0xFFFF)) &&
                         ((devID == (int)dev_devID) || (devID == 0xFFFF)) &&
                         ((vendorID == (int)dev_vendorID) || (vendorID == 0xFFFF)) &&
                         ((progif == (int)dev_progIF) || (progif == 0xFFFF));
            if (!match)
                continue;

            print_str("[CoreDriver] Load module:");
            print_str(exec_str);
            print_str("\r\n");

            void *mod_loc = NULL;
            size_t len = 0;
            if (!Initrd_GetFile(exec_str, &mod_loc, &len))
                PANIC("[CoreDriver] Failed to find module!");

            if (mod_loc == NULL || len < sizeof(ModuleHeader))
                PANIC("[CoreDriver] Invalid module header");
            ModuleHeader *hdr = (ModuleHeader *)mod_loc;
            if (hdr->uncompressed_len == 0 ||
                (size_t)hdr->uncompressed_len > len - sizeof(ModuleHeader))
                PANIC("[CoreDriver] Invalid module size");
            if (hdr->elf_len == 0 || hdr->elf_len != hdr->uncompressed_len ||
                (size_t)hdr->elf_len != len - sizeof(ModuleHeader) ||
                VerifyModuleWithKeys(hdr, len, CARDINAL_KMOD_HMAC_KEY,
                                     CARDINAL_SERV_HMAC_KEY) != 0)
                PANIC("[CoreDriver] Module signature verification failed");

            // Align the in-place-loaded ELF as module_load() does.
            enum { MOD_ALIGN = 64 };
            uint8_t *raw = (uint8_t *)malloc((size_t)hdr->uncompressed_len + MOD_ALIGN);
            if (raw == NULL)
                PANIC("[CoreDriver] module load buffer alloc failed.");
            uint8_t *elf = (uint8_t *)(((uintptr_t)raw + (MOD_ALIGN - 1)) &
                                       ~(uintptr_t)(MOD_ALIGN - 1));
            memcpy(elf, hdr->data, hdr->uncompressed_len);

            int (*entry_pt)() = NULL;
            if (elf_load(elf, hdr->uncompressed_len, &entry_pt))
                PANIC("[CoreDriver] Elf load failed");
            int (*entry_pt_real)(void *) = (int (*)(void *))entry_pt;

            char tmp_entry_addr[20];
            print_str("[CoreDriver] Device ECAM at ");
            print_str(ltoa(ecam_addr, tmp_entry_addr, 16));
            print_str("\r\n");
            print_str("[CoreDriver] LOADED at ");
            print_str(ltoa((uint64_t)entry_pt, tmp_entry_addr, 16));
            print_str("\r\n");

            int err = entry_pt_real((void *)ecam_addr);
            char idx2[10];
            print_str("[CoreDriver] Return value:");
            print_str(itoa(err, idx2, 16));
            print_str("\r\n");
            if (err != 0)
                PANIC("[CoreDriver] module_init FAILED");
            loaded = true;
        }
    }

    coredriver_register_tests();
    return 0;
}