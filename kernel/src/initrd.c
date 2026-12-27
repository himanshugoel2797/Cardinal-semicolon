/**
 * Copyright (c) 2017 Himanshu Goel
 *
 * This software is released under the MIT License.
 * https://opensource.org/licenses/MIT
 */

#include "initrd.h"
#include "boot_information.h"

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdbool.h>

typedef struct TARHeader
{
    char filename[100];
    char mode[8];
    char uid[8];
    char gid[8];
    char size[12];
    char mtime[12];
    char chksum[8];
    char typeflag[1];
} TARHeader;

static size_t tar_strnlen(const char *str, size_t max_len)
{
    size_t len = 0;
    while (len < max_len && str[len] != '\0')
        len++;
    return len;
}

static bool parse_tar_size(const char *in, size_t in_len, size_t *out)
{
    if (in == NULL || out == NULL || in_len == 0)
        return false;

    size_t i = 0;
    while (i < in_len && in[i] == ' ')
        i++;

    size_t value = 0;
    bool saw_digit = false;
    while (i < in_len && in[i] >= '0' && in[i] <= '7')
    {
        size_t digit = (size_t)(in[i] - '0');
        if (value > ((size_t)-1 - digit) / 8)
            return false;
        value = value * 8 + digit;
        saw_digit = true;
        i++;
    }

    if (!saw_digit)
        return false;

    while (i < in_len && (in[i] == ' ' || in[i] == '\0'))
        i++;

    if (i != in_len)
        return false;

    *out = value;
    return true;
}

unsigned int getsize(const char *in)
{
    size_t value = 0;
    if (!parse_tar_size(in, 12, &value) || value > 0xFFFFFFFFu)
        return 0;
    return (unsigned int)value;
}

bool Initrd_GetFile(const char *file,
                    void **loc,
                    size_t *size)
{
    if (file == NULL || loc == NULL || size == NULL)
        return false;

    *loc = NULL;
    *size = 0;

    CardinalBootInfo *bootInfo = GetBootInfo();
    if ((bootInfo->InitrdStartAddress == 0) || (bootInfo->InitrdLength == 0))
        return false;

    //TODO: Poll serial port for updated initrd, if available, download into ram and update boot information

    uintptr_t start = (uintptr_t)bootInfo->InitrdStartAddress;
    if (bootInfo->InitrdLength > (uint64_t)((uintptr_t)-1 - start))
        return false;

    size_t total = (size_t)bootInfo->InitrdLength;
    uintptr_t end = start + total;
    uintptr_t cur = start;

    while (end - cur >= 512)
    {
        TARHeader *file_entry = (TARHeader *)cur;

        // End-of-archive marker.
        if (file_entry->filename[0] == 0)
            break;

        size_t file_size = 0;
        if (!parse_tar_size(file_entry->size, sizeof(file_entry->size),
                            &file_size))
            return false;

        uintptr_t data = cur + 512;
        if (file_size > (size_t)(end - data))
            return false;

        size_t entry_name_len =
            tar_strnlen(file_entry->filename, sizeof(file_entry->filename));
        size_t file_name_len =
            tar_strnlen(file, sizeof(file_entry->filename) + 1);

        if (entry_name_len == file_name_len &&
            strncmp(file_entry->filename, file, entry_name_len) == 0)
        {
            *loc = (void *)data;
            *size = file_size;
            return true;
        }

        if (file_size > (size_t)-1 - 511)
            return false;
        size_t padded = (file_size + 511) & ~(size_t)511;
        if (padded > (size_t)(end - data))
            return false;

        cur = data + padded;
    }

    return false;
}
