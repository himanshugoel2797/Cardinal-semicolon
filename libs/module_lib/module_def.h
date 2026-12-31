#ifndef CARDINAL_MODULE_DEF_H
#define CARDINAL_MODULE_DEF_H

#include <stddef.h>
#include <stdint.h>

#define MODULE_HEADER_MAGIC ("CELF")

typedef struct {
    uint64_t **dest_addr; // Pointer to function pointer
    uint32_t idx;
} ImportFunction;

typedef struct {
    uint64_t module_nid;
    uint32_t function_cnt;
    ImportFunction *functions;
} Import;

typedef struct {
    uint16_t min_ver;
    uint64_t *func_ptr; // Function Pointer
} Export;

typedef struct {
    char magic[4]; //'CELF'
    char module_name[256];
    char dev_name[256];
    char dev_name2[256];
    uint16_t major_ver;
    uint16_t minor_ver;
    uint32_t elf_len;
    uint32_t uncompressed_len;
    uint64_t module_nid;
    uint8_t key_hash[256 / 8];
    uint8_t hash[256 / 8];
    uint8_t data[0];
} ModuleHeader;

// `buf_len` is the total size of the buffer starting at hdr (header plus
// payload); hdr->elf_len must fit within it.
//
// Both VerifyModule() and BuildModuleHeader() take the signing key as a
// 64-character hex string (exactly 32 key bytes); short/odd/oversized keys are
// rejected rather than silently zero-extended.
int VerifyModule(ModuleHeader *hdr, size_t buf_len, const char *key);

// Verify against up to two signing keys (e.g. kernel-module and service keys).
// Returns 0 if either key verifies the header+payload.
int VerifyModuleWithKeys(ModuleHeader *hdr, size_t buf_len,
                         const char *key1, const char *key2);

int BuildModuleHeader(ModuleHeader *hdr, const char *module_name,
                      const char *dev_name, const char *dev_name2,
                      const char *min_ver, const char *maj_ver, const char *key,
                      uint8_t *elf, size_t elf_len, size_t uncompressed_len);

#endif