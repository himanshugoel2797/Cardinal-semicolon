#ifndef CARDINAL_AES_HMAC_H
#define CARDINAL_AES_HMAC_H

#include "sha256.h"
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint8_t o_key_pad[256 / 8];
    SHA256_CTX hash_ctx;
} hmac_ctx;

// This is the module-signing MAC (non-standard: hashes a fixed 32-byte key and
// uses 32-byte pads). key_len must be exactly 32; shorter/longer keys are
// rejected instead of reading past the caller's buffer.
int hmac_init(hmac_ctx *ctx, const uint8_t *key, size_t key_len);

int hmac_update(hmac_ctx *ctx, const uint8_t *message, size_t message_len);

int hmac_final(hmac_ctx *ctx, uint8_t *result);

#endif