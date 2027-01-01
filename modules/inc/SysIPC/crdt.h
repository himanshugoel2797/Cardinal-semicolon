// Copyright (c) 2026 Himanshu Goel
// MIT License
//
// Bounded CRDT v2 descriptor validator/registry helpers for SysIPC.
#ifndef CARDINAL_SYSIPC_CRDT_H
#define CARDINAL_SYSIPC_CRDT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <cardinal/cs_error.h>

typedef struct crdt_info {
    uint64_t schema_hash;
    uint32_t ntypes;
    uint32_t ninterfaces;
    uint32_t nfunctions;
} crdt_info_t;

// Validate a CRDT v2 descriptor blob (magic/version/bounds/hashes/type refs).
cs_error crdt_validate(const void *data, size_t len, crdt_info_t *out_info);

// Find an interface descriptor by name; returns CS_DNE if not present.
cs_error crdt_find_interface(const void *data, size_t len, const char *name,
                             uint64_t *out_hash, uint32_t *out_ops);

// True iff both descriptors contain interface `name` with the same schema hash.
bool crdt_interface_compatible(const void *a, size_t alen,
                               const void *b, size_t blen,
                               const char *name);

#endif
