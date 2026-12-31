// Copyright (c) 2026 Himanshu Goel
//
// This software is released under the MIT License.
// https://opensource.org/licenses/MIT
//
// CELF module header build/verify round-trip and signing-key length validation.

#include <stdint.h>
#include <string.h>

#include "test_framework.h"
#include "module_def.h"

static const char *module_key =
    "000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f";
static const char *module_wrong_key =
    "ff0102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f";

struct module_image {
    ModuleHeader hdr;
    uint8_t payload[16];
};

void test_module(void) {
    printf("[module]\n");

    uint8_t elf[16];
    for (int i = 0; i < 16; i++)
        elf[i] = (uint8_t)(0xa0 + i);

    struct module_image img;
    memset(&img, 0, sizeof(img));

    CHECK(BuildModuleHeader(&img.hdr, "test_mod", "dev", "dev2", "0000", "0000",
                            module_key, elf, sizeof(elf), sizeof(elf)) == 0);
    memcpy(img.payload, elf, sizeof(elf));

    size_t total = sizeof(ModuleHeader) + sizeof(elf);
    CHECK(VerifyModule(&img.hdr, total, module_key) == 0);
    CHECK(VerifyModule(&img.hdr, total, module_wrong_key) != 0);
    CHECK(VerifyModule(&img.hdr, sizeof(ModuleHeader), module_key) != 0);
    CHECK(VerifyModuleWithKeys(&img.hdr, total, module_wrong_key, module_key) == 0);
    CHECK(VerifyModuleWithKeys(&img.hdr, total, module_wrong_key, module_wrong_key) != 0);
    CHECK(VerifyModuleWithKeys(&img.hdr, total, NULL, NULL) != 0);

    // Payload tampering must invalidate the HMAC.
    img.payload[0] ^= 0x01;
    CHECK(VerifyModule(&img.hdr, total, module_key) != 0);
    img.payload[0] ^= 0x01;
    CHECK(VerifyModule(&img.hdr, total, module_key) == 0);

    // Short/odd/oversized keys are rejected, not zero-extended.
    char overlong[66];
    memcpy(overlong, module_key, 64);
    overlong[64] = '0';
    overlong[65] = '0';
    CHECK(BuildModuleHeader(&img.hdr, "test_mod", "dev", "dev2", "0000", "0000",
                            "0102", elf, sizeof(elf), sizeof(elf)) != 0);
    CHECK(BuildModuleHeader(&img.hdr, "test_mod", "dev", "dev2", "0000", "0000",
                            "0", elf, sizeof(elf), sizeof(elf)) != 0);
    CHECK(BuildModuleHeader(&img.hdr, "test_mod", "dev", "dev2", "0000", "0000",
                            "", elf, sizeof(elf), sizeof(elf)) != 0);
    CHECK(BuildModuleHeader(&img.hdr, "test_mod", "dev", "dev2", "0000", "0000",
                            overlong, elf, sizeof(elf), sizeof(elf)) != 0);
    CHECK(VerifyModule(&img.hdr, total, "0102") != 0);
    CHECK(VerifyModule(&img.hdr, total, overlong) != 0);
}
