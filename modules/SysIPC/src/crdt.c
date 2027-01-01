// Copyright (c) 2026 Himanshu Goel
// MIT License
//
// Bounded CRDT v2 descriptor parser for SysIPC. See tools/cardinal_lisp/descriptors.py
// for the canonical encoder and format description.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "crdt.h"

#define CRDT_MAX_TYPES 4096u
#define CRDT_MAX_INTERFACES 1024u
#define CRDT_MAX_FUNCTIONS 4096u
#define CRDT_MAX_MEMBERS 4096u
#define CRDT_MAX_STRING 4096u

typedef struct {
    const uint8_t *p;
    size_t len;
    size_t off;
} crdt_rd_t;

static bool crdt_need(crdt_rd_t *r, size_t n)
{
    if (n > r->len - r->off)
        return false;
    return true;
}

static bool crdt_u8(crdt_rd_t *r, uint8_t *out)
{
    if (!crdt_need(r, 1))
        return false;
    *out = r->p[r->off++];
    return true;
}

static bool crdt_u16(crdt_rd_t *r, uint16_t *out)
{
    if (!crdt_need(r, 2))
        return false;
    *out = (uint16_t)r->p[r->off] | ((uint16_t)r->p[r->off + 1] << 8);
    r->off += 2;
    return true;
}

static bool crdt_u32(crdt_rd_t *r, uint32_t *out)
{
    if (!crdt_need(r, 4))
        return false;
    *out = (uint32_t)r->p[r->off] |
           ((uint32_t)r->p[r->off + 1] << 8) |
           ((uint32_t)r->p[r->off + 2] << 16) |
           ((uint32_t)r->p[r->off + 3] << 24);
    r->off += 4;
    return true;
}

static bool crdt_u64(crdt_rd_t *r, uint64_t *out)
{
    if (!crdt_need(r, 8))
        return false;
    uint64_t v = 0;
    for (int i = 0; i < 8; i++)
        v |= (uint64_t)r->p[r->off + i] << (8 * i);
    r->off += 8;
    *out = v;
    return true;
}

static bool crdt_valid_utf8(const uint8_t *p, size_t n)
{
    size_t i = 0;
    while (i < n) {
        uint8_t c = p[i];
        if (c <= 0x7F) {
            i++;
            continue;
        }
        if (c >= 0xC2 && c <= 0xDF) {
            if (i + 1 >= n || (p[i + 1] & 0xC0) != 0x80)
                return false;
            i += 2;
            continue;
        }
        if (c >= 0xE0 && c <= 0xEF) {
            if (i + 2 >= n)
                return false;
            uint8_t c1 = p[i + 1], c2 = p[i + 2];
            if ((c1 & 0xC0) != 0x80 || (c2 & 0xC0) != 0x80)
                return false;
            if (c == 0xE0 && c1 < 0xA0)
                return false; // overlong
            if (c == 0xED && c1 > 0x9F)
                return false; // surrogate
            i += 3;
            continue;
        }
        if (c >= 0xF0 && c <= 0xF4) {
            if (i + 3 >= n)
                return false;
            uint8_t c1 = p[i + 1], c2 = p[i + 2], c3 = p[i + 3];
            if ((c1 & 0xC0) != 0x80 || (c2 & 0xC0) != 0x80 ||
                (c3 & 0xC0) != 0x80)
                return false;
            if (c == 0xF0 && c1 < 0x90)
                return false; // overlong
            if (c == 0xF4 && c1 > 0x8F)
                return false; // > U+10FFFF
            i += 4;
            continue;
        }
        return false;
    }
    return true;
}

static bool crdt_str(crdt_rd_t *r, const uint8_t **out_ptr, uint32_t *out_len)
{
    uint32_t n = 0;
    if (!crdt_u32(r, &n) || n > CRDT_MAX_STRING || !crdt_need(r, n))
        return false;
    if (!crdt_valid_utf8(r->p + r->off, n))
        return false;
    if (out_ptr != NULL)
        *out_ptr = r->p + r->off;
    if (out_len != NULL)
        *out_len = n;
    r->off += n;
    return true;
}

static bool crdt_str_eq(const uint8_t *p, uint32_t len, const char *name)
{
    if (name == NULL)
        return false;
    size_t n = strlen(name);
    return n == len && memcmp(p, name, n) == 0;
}

static uint64_t crdt_fnv1a64(const uint8_t *data, size_t len)
{
    uint64_t h = 0xCBF29CE484222325ULL;
    for (size_t i = 0; i < len; i++) {
        h ^= data[i];
        h *= 0x100000001B3ULL;
    }
    return h;
}

static uint64_t crdt_fnv1a64_three(const uint8_t *a, size_t alen,
                                   const uint8_t *b, size_t blen,
                                   const uint8_t *c, size_t clen)
{
    uint64_t h = 0xCBF29CE484222325ULL;
    for (size_t i = 0; i < alen; i++) {
        h ^= a[i];
        h *= 0x100000001B3ULL;
    }
    for (size_t i = 0; i < blen; i++) {
        h ^= b[i];
        h *= 0x100000001B3ULL;
    }
    for (size_t i = 0; i < clen; i++) {
        h ^= c[i];
        h *= 0x100000001B3ULL;
    }
    return h;
}

static int crdt_cmp_u32(const void *a, const void *b)
{
    uint32_t x = *(const uint32_t *)a;
    uint32_t y = *(const uint32_t *)b;
    return (x > y) - (x < y);
}

static bool crdt_has_type(const uint32_t *ids, uint32_t n, uint32_t id)
{
    if (id == 0)
        return false;
    uint32_t lo = 0, hi = n;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (ids[mid] == id)
            return true;
        if (ids[mid] < id)
            lo = mid + 1;
        else
            hi = mid;
    }
    return false;
}

static bool crdt_skip_type(crdt_rd_t *r)
{
    uint32_t u = 0;
    uint8_t kind = 0;
    if (!crdt_u32(r, &u) || u == 0) // id
        return false;
    if (!crdt_str(r, NULL, NULL))
        return false;
    if (!crdt_u8(r, &kind) || !crdt_u32(r, &u) || !crdt_u32(r, &u))
        return false;
    if (kind == 0) {
        uint8_t prim = 0;
        return crdt_u8(r, &prim) && prim <= 16;
    }
    if (kind == 1) {
        uint32_t nf = 0;
        if (!crdt_u32(r, &nf) || nf > CRDT_MAX_MEMBERS)
            return false;
        for (uint32_t i = 0; i < nf; i++) {
            if (!crdt_str(r, NULL, NULL) || !crdt_u32(r, &u) || !crdt_u32(r, &u))
                return false;
        }
        return true;
    }
    if (kind == 2) {
        uint32_t nv = 0;
        if (!crdt_u32(r, &nv) || nv > CRDT_MAX_MEMBERS)
            return false;
        for (uint32_t i = 0; i < nv; i++) {
            uint8_t has = 0;
            if (!crdt_str(r, NULL, NULL) || !crdt_u8(r, &has) || has > 1 || !crdt_u32(r, &u))
                return false;
        }
        return true;
    }
    if (kind == 3)
        return crdt_u32(r, &u);
    return false;
}

static bool crdt_skip_metadata(crdt_rd_t *r)
{
    uint8_t has_module = 0;
    uint32_t count = 0;
    if (!crdt_u8(r, &has_module) || has_module > 1u)
        return false;
    if (has_module && !crdt_str(r, NULL, NULL))
        return false;
    for (int part = 0; part < 2; part++) {
        if (!crdt_u32(r, &count) || count > CRDT_MAX_MEMBERS)
            return false;
        for (uint32_t i = 0; i < count; i++)
            if (!crdt_str(r, NULL, NULL))
                return false;
    }
    return true;
}

static cs_error crdt_parse(const void *data, size_t len, const char *target_iface,
                           crdt_info_t *out_info, uint64_t *out_iface_hash,
                           uint32_t *out_iface_ops)
{
    if (data == NULL || len < 28)
        return CS_INVALIDARG;
    const uint8_t *b = (const uint8_t *)data;
    if (memcmp(b, "CRDT", 4) != 0)
        return CS_FAILURE;
    crdt_rd_t r = { b, len, 4 };
    uint16_t version = 0, flags = 0;
    uint64_t schema_hash = 0;
    uint32_t ntypes = 0, ninterfaces = 0, nfunctions = 0;
    if (!crdt_u16(&r, &version) || version != 2 || !crdt_u16(&r, &flags) ||
        !crdt_u64(&r, &schema_hash) || !crdt_u32(&r, &ntypes) ||
        !crdt_u32(&r, &ninterfaces) || !crdt_u32(&r, &nfunctions))
        return CS_FAILURE;
    if ((flags & ~3u) != 0)
        return CS_FAILURE;
    if (ntypes > CRDT_MAX_TYPES || ninterfaces > CRDT_MAX_INTERFACES ||
        nfunctions > CRDT_MAX_FUNCTIONS)
        return CS_FAILURE;
    size_t payload_start = r.off;
    if (crdt_fnv1a64(b + payload_start, len - payload_start) != schema_hash)
        return CS_FAILURE;

    // Collect type IDs and parse type structures (references validated in
    // the next pass after sorting IDs).
    uint32_t *type_ids = NULL;
    if (ntypes > 0) {
        type_ids = (uint32_t *)malloc((size_t)ntypes * sizeof(uint32_t));
        if (type_ids == NULL)
            return CS_OUTOFMEM;
    }
    uint32_t got = 0;
    crdt_rd_t r2 = { b, len, payload_start };
    for (uint32_t i = 0; i < ntypes; i++) {
        uint32_t id = 0, size = 0, align = 0, u = 0;
        uint8_t kind = 0;
        if (!crdt_u32(&r2, &id) || id == 0 ||
            !crdt_str(&r2, NULL, NULL) || !crdt_u8(&r2, &kind) ||
            !crdt_u32(&r2, &size) || !crdt_u32(&r2, &align)) {
            free(type_ids);
            return CS_FAILURE;
        }
        type_ids[got++] = id;
        if (kind == 0) {
            uint8_t prim = 0;
            if (!crdt_u8(&r2, &prim) || prim > 16) {
                free(type_ids);
                return CS_FAILURE;
            }
        } else if (kind == 1) {
            uint32_t nf = 0;
            if (!crdt_u32(&r2, &nf) || nf > CRDT_MAX_MEMBERS) {
                free(type_ids);
                return CS_FAILURE;
            }
            for (uint32_t f = 0; f < nf; f++) {
                if (!crdt_str(&r2, NULL, NULL) || !crdt_u32(&r2, &u) ||
                    !crdt_u32(&r2, &u)) {
                    free(type_ids);
                    return CS_FAILURE;
                }
            }
        } else if (kind == 2) {
            uint32_t nv = 0;
            if (!crdt_u32(&r2, &nv) || nv > CRDT_MAX_MEMBERS) {
                free(type_ids);
                return CS_FAILURE;
            }
            for (uint32_t v = 0; v < nv; v++) {
                uint8_t has = 0;
                if (!crdt_str(&r2, NULL, NULL) || !crdt_u8(&r2, &has) || has > 1 ||
                    !crdt_u32(&r2, &u)) {
                    free(type_ids);
                    return CS_FAILURE;
                }
            }
        } else if (kind == 3) {
            if (!crdt_u32(&r2, &u)) {
                free(type_ids);
                return CS_FAILURE;
            }
        } else {
            free(type_ids);
            return CS_FAILURE;
        }
    }
    if (got > 1) {
        qsort(type_ids, got, sizeof(uint32_t), crdt_cmp_u32);
        for (uint32_t i = 1; i < got; i++) {
            if (type_ids[i] == type_ids[i - 1]) {
                free(type_ids);
                return CS_FAILURE;
            }
        }
    }

    // Third pass over types to validate references now that IDs are known.
    crdt_rd_t r3 = { b, len, payload_start };
    for (uint32_t i = 0; i < ntypes; i++) {
        uint32_t id = 0, size = 0, align = 0, u = 0;
        uint8_t kind = 0;
        if (!crdt_u32(&r3, &id) || !crdt_str(&r3, NULL, NULL) ||
            !crdt_u8(&r3, &kind) || !crdt_u32(&r3, &size) || !crdt_u32(&r3, &align)) {
            free(type_ids);
            return CS_FAILURE;
        }
        if (kind == 0) {
            uint8_t prim = 0;
            if (!crdt_u8(&r3, &prim)) {
                free(type_ids);
                return CS_FAILURE;
            }
        } else if (kind == 1) {
            uint32_t nf = 0;
            if (!crdt_u32(&r3, &nf)) {
                free(type_ids);
                return CS_FAILURE;
            }
            for (uint32_t f = 0; f < nf; f++) {
                uint32_t tid = 0, off = 0;
                if (!crdt_str(&r3, NULL, NULL) || !crdt_u32(&r3, &tid) ||
                    !crdt_u32(&r3, &off) || !crdt_has_type(type_ids, got, tid)) {
                    free(type_ids);
                    return CS_FAILURE;
                }
            }
        } else if (kind == 2) {
            uint32_t nv = 0;
            if (!crdt_u32(&r3, &nv)) {
                free(type_ids);
                return CS_FAILURE;
            }
            for (uint32_t v = 0; v < nv; v++) {
                uint8_t has = 0;
                uint32_t tid = 0;
                if (!crdt_str(&r3, NULL, NULL) || !crdt_u8(&r3, &has) || has > 1 ||
                    !crdt_u32(&r3, &tid) ||
                    (has && !crdt_has_type(type_ids, got, tid))) {
                    free(type_ids);
                    return CS_FAILURE;
                }
            }
        } else if (kind == 3) {
            uint32_t tid = 0;
            if (!crdt_u32(&r3, &tid) || !crdt_has_type(type_ids, got, tid)) {
                free(type_ids);
                return CS_FAILURE;
            }
        } else {
            free(type_ids);
            return CS_FAILURE;
        }
    }

    bool found = false;
    uint64_t found_hash = 0;
    uint32_t found_ops = 0;
    size_t types_end = r2.off;

    // Interfaces.
    for (uint32_t i = 0; i < ninterfaces; i++) {
        size_t iface_start = r2.off;
        const uint8_t *iname = NULL;
        uint32_t iname_len = 0;
        if (!crdt_str(&r2, &iname, &iname_len)) {
            free(type_ids);
            return CS_FAILURE;
        }
        size_t name_end = r2.off;
        uint64_t ihash = 0;
        if (!crdt_u64(&r2, &ihash)) {
            free(type_ids);
            return CS_FAILURE;
        }
        size_t ops_start = r2.off;
        uint32_t nops = 0;
        if (!crdt_u32(&r2, &nops) || nops > CRDT_MAX_MEMBERS) {
            free(type_ids);
            return CS_FAILURE;
        }
        for (uint32_t o = 0; o < nops; o++) {
            uint8_t oflags = 0;
            uint32_t nparams = 0, tid = 0;
            if (!crdt_str(&r2, NULL, NULL) || !crdt_u8(&r2, &oflags) || (oflags & ~1u) ||
                !crdt_u32(&r2, &nparams) || nparams > CRDT_MAX_MEMBERS) {
                free(type_ids);
                return CS_FAILURE;
            }
            for (uint32_t p = 0; p < nparams; p++) {
                if (!crdt_str(&r2, NULL, NULL) || !crdt_u32(&r2, &tid) ||
                    !crdt_has_type(type_ids, got, tid)) {
                    free(type_ids);
                    return CS_FAILURE;
                }
            }
            if (!crdt_u32(&r2, &tid) || !crdt_has_type(type_ids, got, tid)) {
                free(type_ids);
                return CS_FAILURE;
            }
        }
        size_t ops_end = r2.off;
        if (crdt_fnv1a64_three(b + payload_start, types_end - payload_start,
                               b + iface_start, name_end - iface_start,
                               b + ops_start, ops_end - ops_start) != ihash) {
            free(type_ids);
            return CS_FAILURE;
        }
        if (target_iface != NULL && !found && crdt_str_eq(iname, iname_len, target_iface)) {
            found = true;
            found_hash = ihash;
            found_ops = nops;
        }
    }

    // Functions.
    for (uint32_t i = 0; i < nfunctions; i++) {
        uint8_t fflags = 0;
        uint32_t nparams = 0, tid = 0;
        if (!crdt_str(&r2, NULL, NULL) || !crdt_u8(&r2, &fflags) || (fflags & ~1u) ||
            !crdt_u32(&r2, &nparams) || nparams > CRDT_MAX_MEMBERS) {
            free(type_ids);
            return CS_FAILURE;
        }
        for (uint32_t p = 0; p < nparams; p++) {
            if (!crdt_str(&r2, NULL, NULL) || !crdt_u32(&r2, &tid) ||
                !crdt_has_type(type_ids, got, tid)) {
                free(type_ids);
                return CS_FAILURE;
            }
        }
        if (!crdt_u32(&r2, &tid) || !crdt_has_type(type_ids, got, tid)) {
            free(type_ids);
            return CS_FAILURE;
        }
        if (fflags & 1u) {
            if (!crdt_str(&r2, NULL, NULL)) {
                free(type_ids);
                return CS_FAILURE;
            }
        }
    }
    if ((flags & 2u) != 0 && !crdt_skip_metadata(&r2)) {
        free(type_ids);
        return CS_FAILURE;
    }
    if (r2.off != len) {
        free(type_ids);
        return CS_FAILURE;
    }
    free(type_ids);

    if (out_info != NULL) {
        out_info->schema_hash = schema_hash;
        out_info->ntypes = ntypes;
        out_info->ninterfaces = ninterfaces;
        out_info->nfunctions = nfunctions;
    }
    if (target_iface != NULL) {
        if (!found)
            return CS_DNE;
        if (out_iface_hash != NULL)
            *out_iface_hash = found_hash;
        if (out_iface_ops != NULL)
            *out_iface_ops = found_ops;
    }
    (void)flags;
    return CS_OK;
}

cs_error crdt_validate(const void *data, size_t len, crdt_info_t *out_info)
{
    return crdt_parse(data, len, NULL, out_info, NULL, NULL);
}

cs_error crdt_find_interface(const void *data, size_t len, const char *name,
                             uint64_t *out_hash, uint32_t *out_ops)
{
    if (name == NULL)
        return CS_INVALIDARG;
    return crdt_parse(data, len, name, NULL, out_hash, out_ops);
}

bool crdt_interface_compatible(const void *a, size_t alen,
                               const void *b, size_t blen,
                               const char *name)
{
    uint64_t ha = 0, hb = 0;
    if (name == NULL)
        return false;
    if (crdt_find_interface(a, alen, name, &ha, NULL) != CS_OK)
        return false;
    if (crdt_find_interface(b, blen, name, &hb, NULL) != CS_OK)
        return false;
    return ha == hb;
}
