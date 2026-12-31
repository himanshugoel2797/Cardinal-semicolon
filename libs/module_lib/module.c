#include "hmac.h"
#include "module_def.h"
#include "sha256.h"
#include <string.h>

uint16_t str2short(const char *val) {

    uint16_t res = 0;

    for (int i = 0; i < 4 && val[i] != 0; i++) {
        uint8_t res0 = 0;

        res = res << 4;

        if (val[i] >= '0' && val[i] <= '9')
            res0 = val[i] - '0';
        else if (val[i] >= 'a' && val[i] <= 'f')
            res0 = val[i] - 'a' + 10;
        else if (val[i] >= 'A' && val[i] <= 'F')
            res0 = val[i] - 'A' + 10;

        res |= res0;
    }

    return res;
}

uint8_t str2byte(const char *val) {

    uint8_t res = 0;

    for (int i = 0; i < 2 && val[i] != 0; i++) {
        uint8_t res0 = 0;

        res = res << 4;

        if (val[i] >= '0' && val[i] <= '9')
            res0 = val[i] - '0';
        else if (val[i] >= 'a' && val[i] <= 'f')
            res0 = val[i] - 'a' + 10;
        else if (val[i] >= 'A' && val[i] <= 'F')
            res0 = val[i] - 'A' + 10;

        res |= res0;
    }

    return res;
}

static int hex_digit(char c, uint8_t *out) {
    if (c >= '0' && c <= '9')
        *out = (uint8_t)(c - '0');
    else if (c >= 'a' && c <= 'f')
        *out = (uint8_t)(c - 'a' + 10);
    else if (c >= 'A' && c <= 'F')
        *out = (uint8_t)(c - 'A' + 10);
    else
        return -1;
    return 0;
}

// Parse a 64-character hex key into exactly 32 bytes. Rejecting every other
// length prevents distinct short keys from colliding via zero-extension and
// avoids hashing uninitialised bytes.
static int parse_key_hex(const char *key, uint8_t out[256 / 8]) {
    if (key == NULL || out == NULL)
        return -1;

    size_t idx = 0;
    while (*key != 0) {
        if (idx >= (256 / 8))
            return -1;

        uint8_t hi = 0;
        uint8_t lo = 0;
        if (hex_digit(key[0], &hi) != 0)
            return -1;
        if (key[1] == 0 || hex_digit(key[1], &lo) != 0)
            return -1;

        out[idx++] = (uint8_t)((hi << 4) | lo);
        key += 2;
    }
    return idx == (256 / 8) ? 0 : -1;
}

static int bytes_equal(const uint8_t *a, const uint8_t *b, size_t len) {
    uint8_t diff = 0;
    for (size_t i = 0; i < len; i++)
        diff |= (uint8_t)(a[i] ^ b[i]);
    return diff == 0;
}

int VerifyModule(ModuleHeader *hdr, size_t buf_len, const char *key) {

    if (hdr == NULL || key == NULL)
        return -1;
    if (buf_len < sizeof(ModuleHeader))
        return -1;
    if (hdr->elf_len > buf_len - sizeof(ModuleHeader))
        return -1;

    uint8_t key_i[256 / 8];
    if (parse_key_hex(key, key_i) != 0)
        return -1;

    ModuleHeader m_hdr;
    memcpy(&m_hdr, hdr, sizeof(ModuleHeader));
    memset(m_hdr.hash, 0, 256 / 8);

    {
        // magic is a 4-byte tag (not NUL-terminated); compare exactly its width.
        if (memcmp(hdr->magic, MODULE_HEADER_MAGIC, sizeof(hdr->magic)) != 0)
            return -1;
    }

    // Compute the key hash first to determine we're working with the right key
    {
        uint8_t key_hash[256 / 8];

        SHA256_CTX ctx;
        sha256_init(&ctx);
        sha256_update(&ctx, key_i, sizeof(key_i));
        sha256_final(&ctx, key_hash);

        if (!bytes_equal(key_hash, hdr->key_hash, 256 / 8))
            return -1;
    }

    // Compute the overall hash
    {
        uint8_t hash[256 / 8];

        hmac_ctx ctx;
        if (hmac_init(&ctx, key_i, sizeof(key_i)) != 0)
            return -1;
        if (hmac_update(&ctx, (const uint8_t *)&m_hdr, sizeof(ModuleHeader)) != 0)
            return -1;
        if (hmac_update(&ctx, hdr->data, hdr->elf_len) != 0)
            return -1;
        if (hmac_final(&ctx, hash) != 0)
            return -1;

        if (!bytes_equal(hash, hdr->hash, 256 / 8))
            return -1;
    }

    return 0;
}

int VerifyModuleWithKeys(ModuleHeader *hdr, size_t buf_len,
                         const char *key1, const char *key2) {
    if (hdr == NULL)
        return -1;
    if (key1 != NULL && VerifyModule(hdr, buf_len, key1) == 0)
        return 0;
    if (key2 != NULL && VerifyModule(hdr, buf_len, key2) == 0)
        return 0;
    return -1;
}

int BuildModuleHeader(ModuleHeader *hdr, const char *module_name,
                      const char *dev_name, const char *dev_name2,
                      const char *min_ver, const char *maj_ver, const char *key,
                      uint8_t *elf, size_t elf_len, size_t uncompressed_len) {

    if (hdr == NULL || key == NULL || module_name == NULL || dev_name == NULL ||
        dev_name2 == NULL || min_ver == NULL || maj_ver == NULL)
        return -1;
    if (elf == NULL && elf_len != 0)
        return -1;
    if (elf_len > 0xffffffffull || uncompressed_len > 0xffffffffull)
        return -1;

    uint8_t key_i[256 / 8];
    if (parse_key_hex(key, key_i) != 0)
        return -1;

    memset(hdr, 0, sizeof(ModuleHeader));
    // magic is a 4-byte tag (not NUL-terminated); copy exactly its width.
    // sizeof(MODULE_HEADER_MAGIC) is 5 (it counts the literal's NUL) and overran
    // magic[4] by one byte -- harmless at -O0 but _FORTIFY_SOURCE aborts on it.
    strncpy(hdr->magic, MODULE_HEADER_MAGIC, sizeof(hdr->magic));
    strncpy(hdr->module_name, module_name, 256);
    strncpy(hdr->dev_name, dev_name, 256);
    strncpy(hdr->dev_name2, dev_name2, 256);
    hdr->minor_ver = str2short(min_ver);
    hdr->major_ver = str2short(maj_ver);
    hdr->elf_len = elf_len;
    hdr->uncompressed_len = uncompressed_len;

    // Compute the key hash
    {
        SHA256_CTX ctx;
        sha256_init(&ctx);
        sha256_update(&ctx, key_i, sizeof(key_i));
        sha256_final(&ctx, hdr->key_hash);
    }

    // Compute the module hash
    {
        uint8_t tmp_hash[256 / 8];

        SHA256_CTX ctx;
        sha256_init(&ctx);
        sha256_update(&ctx, (uint8_t *)hdr->module_name, 256);
        sha256_update(&ctx, (uint8_t *)hdr->dev_name, 256);
        sha256_update(&ctx, (uint8_t *)hdr->dev_name2, 256);
        sha256_update(&ctx, (uint8_t *)&hdr->major_ver, sizeof(hdr->major_ver));
        sha256_final(&ctx, tmp_hash);

        for (size_t i = 0; i < sizeof(hdr->module_nid); i++) {
            hdr->module_nid = hdr->module_nid << 8;
            hdr->module_nid |= tmp_hash[i];
        }
    }

    // Calculate elf and header hash with key, put them in appropriate field
    {
        hmac_ctx ctx;
        if (hmac_init(&ctx, key_i, sizeof(key_i)) != 0)
            return -1;
        if (hmac_update(&ctx, (const uint8_t *)hdr, sizeof(ModuleHeader)) != 0)
            return -1;
        if (hmac_update(&ctx, elf, elf_len) != 0)
            return -1;
        if (hmac_final(&ctx, hdr->hash) != 0)
            return -1;
    }

    return 0;
}