#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "module_def.h"

static int showHelp(const char *a) {
    printf("%s %s\r\n", a, "[module_name] [dev_name1] [dev_name2] [maj_ver] "
           "[min_ver] [key] [elf] -o [output_file]");
    return -1;
}

static int validate_version(const char *v) {
    if (v == NULL)
        return -1;
    size_t len = strlen(v);
    if (len == 0 || len > 4)
        return -1;
    for (size_t i = 0; i < len; i++) {
        char c = v[i];
        int ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
                 (c >= 'A' && c <= 'F');
        if (!ok)
            return -1;
    }
    return 0;
}

static int validate_elf(const uint8_t *buf, size_t len) {
    if (buf == NULL || len < 64)
        return -1;
    if (buf[0] != 0x7f || buf[1] != 'E' || buf[2] != 'L' || buf[3] != 'F')
        return -1;
    if (buf[4] != 2) // ELFCLASS64
        return -1;
    if (buf[5] != 1) // ELFDATA2LSB
        return -1;
    if (buf[6] != 1) // EV_CURRENT
        return -1;

    // e_type (offset 16) and e_machine (offset 18), little endian. Accept
    // relocatable kernel modules plus executable/shared user images.
    uint16_t e_type = (uint16_t)(buf[16] | ((uint16_t)buf[17] << 8));
    uint16_t e_machine = (uint16_t)(buf[18] | ((uint16_t)buf[19] << 8));
    if (e_type != 1 && e_type != 2 && e_type != 3)
        return -1;
    if (e_machine != 0x3e) // EM_X86_64
        return -1;
    return 0;
}

int main(int argc, char *argv[]) {

    // [module_name] [dev_name1] [dev_name2] [maj_ver] [min_ver] [key] [elf]
    // -o [output_file]

    if (argc != 10)
        return showHelp(argv[0]); // Not enough or too many arguments

    if (strcmp(argv[8], "-o") != 0)
        return showHelp(argv[0]);

    const char *module_name = argv[1];
    const char *dev_name = argv[2];
    const char *dev_name2 = argv[3];
    const char *major_ver = argv[4];
    const char *minor_ver = argv[5];
    const char *key = argv[6];
    const char *elf_path = argv[7];
    const char *output_file = argv[9];

    if (validate_version(major_ver) != 0 || validate_version(minor_ver) != 0) {
        printf("%s\r\n", "Invalid module version.");
        return -1;
    }

    // Read the elf file
    FILE *elf_file = fopen(elf_path, "rb");
    if (elf_file == NULL) {
        printf("%s\r\n", "Cannot open ELF file.");
        return -1;
    }

    if (fseek(elf_file, 0, SEEK_END) != 0) {
        printf("%s\r\n", "Cannot seek ELF file.");
        fclose(elf_file);
        return -1;
    }
    long fsize = ftell(elf_file);
    if (fsize <= 0) {
        printf("%s\r\n", "Cannot determine ELF file size.");
        fclose(elf_file);
        return -1;
    }
    if ((unsigned long long)fsize > 0xffffffffull) {
        printf("%s\r\n", "ELF file too large.");
        fclose(elf_file);
        return -1;
    }
    if (fseek(elf_file, 0, SEEK_SET) != 0) {
        printf("%s\r\n", "Cannot seek ELF file.");
        fclose(elf_file);
        return -1;
    }

    size_t elf_sz = (size_t)fsize;
    uint8_t *src_buffer = malloc(elf_sz);
    if (src_buffer == NULL) {
        printf("%s\r\n", "Failed to allocate memory.");
        fclose(elf_file);
        return -1;
    }
    size_t read_sz = fread(src_buffer, 1, elf_sz, elf_file);
    if (read_sz != elf_sz || ferror(elf_file)) {
        printf("%s\r\n", "Failed to read ELF file.");
        free(src_buffer);
        fclose(elf_file);
        return -1;
    }
    if (fclose(elf_file) != 0) {
        printf("%s\r\n", "Failed to close ELF file.");
        free(src_buffer);
        return -1;
    }

    if (validate_elf(src_buffer, elf_sz) != 0) {
        printf("%s\r\n", "Invalid ELF file.");
        free(src_buffer);
        return -1;
    }

    // Call into the module library to generate the final output
    ModuleHeader hdr;
    if (BuildModuleHeader(&hdr, module_name, dev_name, dev_name2, minor_ver,
                          major_ver, key, src_buffer, elf_sz, elf_sz) != 0) {
        printf("%s\r\n", "Failed to build module header.");
        free(src_buffer);
        return -1;
    }

    FILE *fd = fopen(output_file, "wb");
    if (fd == NULL) {
        printf("%s\r\n", "Cannot open output file.");
        free(src_buffer);
        return -1;
    }

    int ok = 1;
    if (fwrite(&hdr, 1, sizeof(hdr), fd) != sizeof(hdr))
        ok = 0;
    if (ok && fwrite(src_buffer, 1, elf_sz, fd) != elf_sz)
        ok = 0;
    if (fclose(fd) != 0)
        ok = 0;
    free(src_buffer);

    if (!ok) {
        printf("%s\r\n", "Failed to write output file.");
        remove(output_file);
        return -1;
    }

    return 0;
}
