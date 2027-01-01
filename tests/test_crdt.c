// Copyright (c) 2026 Himanshu Goel
// MIT License
//
// Host tests for the C-side CRDT v2 descriptor validator and the Cardinal Lisp
// C bridge header generator.

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <string.h>

#include "test_framework.h"
#include "crdt.h"
#include "crdt_test_descriptor.h"

#define GEN_LEN ((size_t)sizeof(crdt_test_cardinal_types))

// Layout landmarks in the generated crdt_test_interface.cardl descriptor.
// (Verified by the first sanity test below; the fixture is deterministic.)
#define GEN_HDR_LEN 28u
#define GEN_SCHEMA_HASH_OFF 8u
#define GEN_COUNTS_OFF 16u
#define GEN_TYPES_OFF 28u

#define GEN_TYPE0_ID_OFF 28u
#define GEN_TYPE0_NAME_LEN_OFF 32u
#define GEN_TYPE0_KIND_OFF 40u
#define GEN_TYPE0_PRIM_OFF 49u
#define GEN_TYPE1_ID_OFF 50u
#define GEN_TYPE3_ENUM_NVAR_OFF 122u
#define GEN_TYPE3_VARIANT0_HAS_OFF 132u
#define GEN_TYPE3_VARIANT1_HAS_OFF 147u
#define GEN_TYPE3_VARIANT1_TID_OFF 148u
#define GEN_TYPE12_STRUCT_NFIELDS_OFF 350u
#define GEN_TYPE12_FIELD0_TID_OFF 359u
#define GEN_TYPE12_FIELD1_TID_OFF 372u

#define GEN_IFACE_START 508u
#define GEN_IFACE_NAME_LEN_OFF 508u
#define GEN_IFACE_HASH_OFF 519u
#define GEN_IFACE_NAME_END 519u
#define GEN_IFACE_OPS_START 527u
#define GEN_IFACE_NOPS_OFF 527u
#define GEN_IFACE_OPS_END 636u
#define GEN_OP0_FLAGS_OFF 539u
#define GEN_OP0_NPARAMS_OFF 540u
#define GEN_OP0_PARAM0_NAME_LEN_OFF 544u
#define GEN_OP0_PARAM0_TID_OFF 554u
#define GEN_OP0_RET_TID_OFF 572u

#define GEN_FUNC_START 636u
#define GEN_FUNC_NAME_LEN_OFF 636u
#define GEN_FUNC_FLAGS_OFF 644u
#define GEN_FUNC_NPARAMS_OFF 645u
#define GEN_FUNC_RET_TID_OFF 649u

static uint64_t test_fnv1a64(const uint8_t *data, size_t len)
{
    uint64_t h = 0xCBF29CE484222325ULL;
    for (size_t i = 0; i < len; i++) {
        h ^= data[i];
        h *= 0x100000001B3ULL;
    }
    return h;
}

static uint64_t test_fnv1a64_three(const uint8_t *a, size_t alen,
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

static void put_u16le(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xff);
    p[1] = (uint8_t)((v >> 8) & 0xff);
}

static void put_u32le(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xff);
    p[1] = (uint8_t)((v >> 8) & 0xff);
    p[2] = (uint8_t)((v >> 16) & 0xff);
    p[3] = (uint8_t)((v >> 24) & 0xff);
}

static void put_u64le(uint8_t *p, uint64_t v)
{
    for (int i = 0; i < 8; i++)
        p[i] = (uint8_t)((v >> (8 * i)) & 0xff);
}

static uint32_t get_u32le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void gen_copy(uint8_t *buf)
{
    memcpy(buf, crdt_test_cardinal_types, GEN_LEN);
}

static void fix_schema_hash(uint8_t *buf, size_t len)
{
    put_u64le(buf + GEN_SCHEMA_HASH_OFF,
              test_fnv1a64(buf + GEN_HDR_LEN, len - GEN_HDR_LEN));
}

static void fix_gen_iface_hash(uint8_t *buf)
{
    uint64_t h = test_fnv1a64_three(buf + GEN_HDR_LEN,
                                    GEN_IFACE_START - GEN_HDR_LEN,
                                    buf + GEN_IFACE_START,
                                    GEN_IFACE_NAME_END - GEN_IFACE_START,
                                    buf + GEN_IFACE_OPS_START,
                                    GEN_IFACE_OPS_END - GEN_IFACE_OPS_START);
    put_u64le(buf + GEN_IFACE_HASH_OFF, h);
}

// ---------------------------------------------------------------------------
// Small canonical descriptor builder for shapes absent from the generated
// fixture (vec types, extern functions with module strings, extra params).
// ---------------------------------------------------------------------------

typedef struct {
    uint8_t b[2048];
    size_t n;
} tb_t;

typedef struct {
    size_t iface_start;
    size_t iface_name_end;
    size_t iface_hash_off;
    size_t iface_ops_start;
    size_t iface_ops_end;
    size_t iface_nops;
    size_t op_get_flags;
    size_t op_get_param_tid;
    size_t enum_variant_b_has;
    size_t vec_elem;
    size_t fn_foo_flags;
    size_t fn_foo_nparams;
    size_t fn_foo_param_tid;
    size_t fn_ext_flags;
    size_t fn_ext_param_tid;
    size_t fn_ext_module_len;
} custom_offsets_t;

static void tb_bytes(tb_t *t, const void *p, size_t n)
{
    memcpy(t->b + t->n, p, n);
    t->n += n;
}

static void tb_u8(tb_t *t, uint8_t v)
{
    t->b[t->n++] = v;
}

static void tb_u16(tb_t *t, uint16_t v)
{
    put_u16le(t->b + t->n, v);
    t->n += 2;
}

static void tb_u32(tb_t *t, uint32_t v)
{
    put_u32le(t->b + t->n, v);
    t->n += 4;
}

static void tb_u64(tb_t *t, uint64_t v)
{
    put_u64le(t->b + t->n, v);
    t->n += 8;
}

static void tb_str(tb_t *t, const char *s)
{
    size_t n = strlen(s);
    tb_u32(t, (uint32_t)n);
    tb_bytes(t, s, n);
}

static size_t build_custom_descriptor(uint8_t *out, custom_offsets_t *offs)
{
    tb_t t;
    memset(&t, 0, sizeof(t));
    memset(offs, 0, sizeof(*offs));

    // Header: magic, version 2, flags 1, schema hash placeholder, counts.
    tb_bytes(&t, "CRDT", 4);
    tb_u16(&t, 2);
    tb_u16(&t, 1);
    tb_u64(&t, 0);
    tb_u32(&t, 0);
    tb_u32(&t, 0);
    tb_u32(&t, 0);

    // 5 types: void, u32, struct S { f: u32 }, enum E { A, B(u32) }, vec<u32>.
    tb_u32(&t, 1);
    tb_str(&t, "void");
    tb_u8(&t, 0);
    tb_u32(&t, 0);
    tb_u32(&t, 1);
    tb_u8(&t, 0);

    tb_u32(&t, 2);
    tb_str(&t, "u32");
    tb_u8(&t, 0);
    tb_u32(&t, 4);
    tb_u32(&t, 4);
    tb_u8(&t, 8);

    tb_u32(&t, 3);
    tb_str(&t, "struct:S");
    tb_u8(&t, 1);
    tb_u32(&t, 8);
    tb_u32(&t, 4);
    tb_u32(&t, 1);
    tb_str(&t, "f");
    tb_u32(&t, 2);
    tb_u32(&t, 0);

    tb_u32(&t, 4);
    tb_str(&t, "enum:E");
    tb_u8(&t, 2);
    tb_u32(&t, 8);
    tb_u32(&t, 4);
    tb_u32(&t, 2);
    tb_str(&t, "A");
    tb_u8(&t, 0);
    tb_u32(&t, 0);
    tb_str(&t, "B");
    offs->enum_variant_b_has = t.n;
    tb_u8(&t, 1);
    tb_u32(&t, 2);

    tb_u32(&t, 5);
    tb_str(&t, "vec:u32");
    tb_u8(&t, 3);
    tb_u32(&t, 8);
    tb_u32(&t, 8);
    offs->vec_elem = t.n;
    tb_u32(&t, 2);

    // Interface "Iface": get(x: u32) -> u32, oneway ping() -> void.
    offs->iface_start = t.n;
    tb_str(&t, "Iface");
    offs->iface_name_end = t.n;
    offs->iface_hash_off = t.n;
    tb_u64(&t, 0);
    offs->iface_ops_start = t.n;
    offs->iface_nops = t.n;
    tb_u32(&t, 2);

    tb_str(&t, "get");
    offs->op_get_flags = t.n;
    tb_u8(&t, 0);
    tb_u32(&t, 1);
    tb_str(&t, "x");
    offs->op_get_param_tid = t.n;
    tb_u32(&t, 2);
    tb_u32(&t, 2);

    tb_str(&t, "ping");
    tb_u8(&t, 1);
    tb_u32(&t, 0);
    tb_u32(&t, 1);
    offs->iface_ops_end = t.n;

    uint64_t ihash = test_fnv1a64_three(t.b + GEN_HDR_LEN,
                                        offs->iface_start - GEN_HDR_LEN,
                                        t.b + offs->iface_start,
                                        offs->iface_name_end - offs->iface_start,
                                        t.b + offs->iface_ops_start,
                                        offs->iface_ops_end - offs->iface_ops_start);
    put_u64le(t.b + offs->iface_hash_off, ihash);

    // Functions: foo(a: S) -> u32, extern ext(v: vec<u32>) -> void from mod.x.
    tb_str(&t, "foo");
    offs->fn_foo_flags = t.n;
    tb_u8(&t, 0);
    offs->fn_foo_nparams = t.n;
    tb_u32(&t, 1);
    tb_str(&t, "a");
    offs->fn_foo_param_tid = t.n;
    tb_u32(&t, 3);
    tb_u32(&t, 2);

    tb_str(&t, "ext");
    offs->fn_ext_flags = t.n;
    tb_u8(&t, 1);
    tb_u32(&t, 1);
    tb_str(&t, "v");
    offs->fn_ext_param_tid = t.n;
    tb_u32(&t, 5);
    tb_u32(&t, 1);
    offs->fn_ext_module_len = t.n;
    tb_str(&t, "mod.x");

    // Finalize counts and schema hash.
    put_u32le(t.b + GEN_COUNTS_OFF + 0, 5);
    put_u32le(t.b + GEN_COUNTS_OFF + 4, 1);
    put_u32le(t.b + GEN_COUNTS_OFF + 8, 2);
    put_u64le(t.b + GEN_SCHEMA_HASH_OFF,
              test_fnv1a64(t.b + GEN_HDR_LEN, t.n - GEN_HDR_LEN));

    memcpy(out, t.b, t.n);
    return t.n;
}

static void fix_custom_iface_hash(uint8_t *buf, const custom_offsets_t *offs)
{
    uint64_t h = test_fnv1a64_three(buf + GEN_HDR_LEN,
                                    offs->iface_start - GEN_HDR_LEN,
                                    buf + offs->iface_start,
                                    offs->iface_name_end - offs->iface_start,
                                    buf + offs->iface_ops_start,
                                    offs->iface_ops_end - offs->iface_ops_start);
    put_u64le(buf + offs->iface_hash_off, h);
}

// ---------------------------------------------------------------------------
// Tests
// ---------------------------------------------------------------------------

static void test_crdt_valid_and_interfaces(void)
{
    crdt_info_t info;
    CHECK_EQ_U(crdt_validate(crdt_test_cardinal_types, GEN_LEN, &info), CS_OK);
    CHECK_EQ_U(info.schema_hash, CRDT_TEST_SCHEMA_HASH);
    CHECK_EQ_U(info.ntypes, 19);
    CHECK_EQ_U(info.ninterfaces, 1);
    CHECK_EQ_U(info.nfunctions, 1);
    CHECK(info.schema_hash != 0);
    CHECK_EQ_U(crdt_validate(crdt_test_cardinal_types, GEN_LEN, NULL), CS_OK);

    // Sanity-check fixture offsets used by the mutation tests below.
    CHECK_EQ_U(get_u32le(crdt_test_cardinal_types + GEN_COUNTS_OFF + 0), 19);
    CHECK_EQ_U(get_u32le(crdt_test_cardinal_types + GEN_COUNTS_OFF + 4), 1);
    CHECK_EQ_U(get_u32le(crdt_test_cardinal_types + GEN_COUNTS_OFF + 8), 1);
    CHECK_EQ_U(crdt_test_cardinal_types[GEN_TYPE0_KIND_OFF], 0);
    CHECK_EQ_U(crdt_test_cardinal_types[GEN_TYPE0_PRIM_OFF], 1);
    CHECK_EQ_U(crdt_test_cardinal_types[GEN_IFACE_HASH_OFF],
               (uint8_t)(CRDT_TEST_IFACE_STORAGE_HASH & 0xff));
    CHECK_EQ_U(crdt_test_cardinal_types[GEN_IFACE_HASH_OFF + 1],
               (uint8_t)((CRDT_TEST_IFACE_STORAGE_HASH >> 8) & 0xff));

    uint64_t ihash = 0;
    uint32_t iops = 0;
    CHECK_EQ_U(crdt_find_interface(crdt_test_cardinal_types, GEN_LEN,
                                   "Storage", &ihash, &iops), CS_OK);
    CHECK_EQ_U(ihash, CRDT_TEST_IFACE_STORAGE_HASH);
    CHECK_EQ_U(iops, CRDT_TEST_IFACE_STORAGE_OPS);
    CHECK_EQ_U(CRDT_TEST_IFACE_STORAGE_OP_READ, 0);
    CHECK_EQ_U(CRDT_TEST_IFACE_STORAGE_OP_STATUS, 1);
    CHECK_EQ_U(CRDT_TEST_IFACE_STORAGE_OP_NOTIFY, 2);

    // Optional output pointers may each be NULL.
    ihash = 0;
    CHECK_EQ_U(crdt_find_interface(crdt_test_cardinal_types, GEN_LEN,
                                   "Storage", &ihash, NULL), CS_OK);
    CHECK_EQ_U(ihash, CRDT_TEST_IFACE_STORAGE_HASH);
    iops = 0;
    CHECK_EQ_U(crdt_find_interface(crdt_test_cardinal_types, GEN_LEN,
                                   "Storage", NULL, &iops), CS_OK);
    CHECK_EQ_U(iops, CRDT_TEST_IFACE_STORAGE_OPS);
    CHECK_EQ_U(crdt_find_interface(crdt_test_cardinal_types, GEN_LEN,
                                   "Storage", NULL, NULL), CS_OK);

    // Missing / mismatched names return CS_DNE and leave outputs untouched.
    uint64_t sentinel_h = 0x123456789abcdef0ULL;
    uint32_t sentinel_o = 0xdeadbeefU;
    ihash = sentinel_h;
    iops = sentinel_o;
    CHECK_EQ_U(crdt_find_interface(crdt_test_cardinal_types, GEN_LEN,
                                   "Missing", &ihash, &iops), CS_DNE);
    CHECK_EQ_U(ihash, sentinel_h);
    CHECK_EQ_U(iops, sentinel_o);
    CHECK_EQ_U(crdt_find_interface(crdt_test_cardinal_types, GEN_LEN,
                                   "storage", NULL, NULL), CS_DNE);
    CHECK_EQ_U(crdt_find_interface(crdt_test_cardinal_types, GEN_LEN,
                                   "Storage ", NULL, NULL), CS_DNE);
    CHECK_EQ_U(crdt_find_interface(crdt_test_cardinal_types, GEN_LEN,
                                   "", NULL, NULL), CS_DNE);
    CHECK_EQ_U(crdt_find_interface(crdt_test_cardinal_types, GEN_LEN,
                                   NULL, NULL, NULL), CS_INVALIDARG);
    CHECK_EQ_U(crdt_find_interface(NULL, 0, "Storage", NULL, NULL),
               CS_INVALIDARG);
    CHECK_EQ_U(crdt_find_interface(NULL, GEN_LEN, "Storage", NULL, NULL),
               CS_INVALIDARG);

    // Interface compatibility.
    CHECK(crdt_interface_compatible(crdt_test_cardinal_types, GEN_LEN,
                                    crdt_test_cardinal_types, GEN_LEN,
                                    "Storage"));
    CHECK(!crdt_interface_compatible(crdt_test_cardinal_types, GEN_LEN,
                                     crdt_test_cardinal_types, GEN_LEN,
                                     "Missing"));
    CHECK(!crdt_interface_compatible(crdt_test_cardinal_types, GEN_LEN,
                                     crdt_test_cardinal_types, GEN_LEN,
                                     NULL));
    CHECK(!crdt_interface_compatible(NULL, GEN_LEN,
                                     crdt_test_cardinal_types, GEN_LEN,
                                     "Storage"));
    CHECK(!crdt_interface_compatible(crdt_test_cardinal_types, GEN_LEN,
                                     NULL, GEN_LEN, "Storage"));
    CHECK(!crdt_interface_compatible(crdt_test_cardinal_types, 10,
                                     crdt_test_cardinal_types, GEN_LEN,
                                     "Storage"));
    CHECK(!crdt_interface_compatible(crdt_test_cardinal_types, GEN_LEN,
                                     crdt_test_cardinal_types, GEN_LEN - 1,
                                     "Storage"));

    // A valid descriptor that differs only outside the interface body keeps
    // the interface hash and remains compatible.
    uint8_t buf[GEN_LEN];
    gen_copy(buf);
    memcpy(buf + GEN_FUNC_RET_TID_OFF,
           crdt_test_cardinal_types + 401, 4); // u32 type id
    fix_schema_hash(buf, GEN_LEN);
    crdt_info_t changed;
    CHECK_EQ_U(crdt_validate(buf, GEN_LEN, &changed), CS_OK);
    CHECK(changed.schema_hash != CRDT_TEST_SCHEMA_HASH);
    ihash = 0;
    iops = 0;
    CHECK_EQ_U(crdt_find_interface(buf, GEN_LEN, "Storage", &ihash, &iops),
               CS_OK);
    CHECK_EQ_U(ihash, CRDT_TEST_IFACE_STORAGE_HASH);
    CHECK_EQ_U(iops, CRDT_TEST_IFACE_STORAGE_OPS);
    CHECK(crdt_interface_compatible(crdt_test_cardinal_types, GEN_LEN,
                                    buf, GEN_LEN, "Storage"));

    // Changing an interface operation changes its hash while both blobs stay
    // individually valid; compatibility must become false.
    gen_copy(buf);
    memcpy(buf + GEN_OP0_RET_TID_OFF,
           crdt_test_cardinal_types + 422, 4); // u64 type id
    fix_gen_iface_hash(buf);
    fix_schema_hash(buf, GEN_LEN);
    CHECK_EQ_U(crdt_validate(buf, GEN_LEN, NULL), CS_OK);
    ihash = 0;
    CHECK_EQ_U(crdt_find_interface(buf, GEN_LEN, "Storage", &ihash, NULL),
               CS_OK);
    CHECK(ihash != CRDT_TEST_IFACE_STORAGE_HASH);
    CHECK(!crdt_interface_compatible(crdt_test_cardinal_types, GEN_LEN,
                                     buf, GEN_LEN, "Storage"));
}

static void test_crdt_null_and_truncation(void)
{
    crdt_info_t info;
    CHECK_EQ_U(crdt_validate(NULL, 0, NULL), CS_INVALIDARG);
    CHECK_EQ_U(crdt_validate(NULL, 28, NULL), CS_INVALIDARG);
    CHECK_EQ_U(crdt_validate(NULL, GEN_LEN, &info), CS_INVALIDARG);
    CHECK_EQ_U(crdt_validate(crdt_test_cardinal_types, 0, NULL),
               CS_INVALIDARG);
    CHECK_EQ_U(crdt_validate(crdt_test_cardinal_types, 1, NULL),
               CS_INVALIDARG);
    CHECK_EQ_U(crdt_validate(crdt_test_cardinal_types, 27, NULL),
               CS_INVALIDARG);

    // Every proper prefix must fail cleanly (never OK, never crash).
    for (size_t len = 0; len < GEN_LEN; len++) {
        cs_error err = crdt_validate(crdt_test_cardinal_types, len, NULL);
        if (len < GEN_HDR_LEN)
            CHECK_EQ_U(err, CS_INVALIDARG);
        else
            CHECK(err != CS_OK);
    }

    // Truncation with a recomputed schema hash exercises parser bounds rather
    // than short-circuiting on the schema hash mismatch.
    uint8_t buf[GEN_LEN];
    gen_copy(buf);
    size_t cut = GEN_LEN - 1;
    fix_schema_hash(buf, cut);
    CHECK_EQ_U(crdt_validate(buf, cut, NULL), CS_FAILURE);
    gen_copy(buf);
    cut = 100;
    fix_schema_hash(buf, cut);
    CHECK_EQ_U(crdt_validate(buf, cut, NULL), CS_FAILURE);

    CHECK_EQ_U(crdt_find_interface(crdt_test_cardinal_types, 10, "Storage",
                                   NULL, NULL), CS_INVALIDARG);
    CHECK_EQ_U(crdt_find_interface(crdt_test_cardinal_types, 100, "Storage",
                                   NULL, NULL), CS_FAILURE);
}

static void test_crdt_header_errors(void)
{
    uint8_t buf[GEN_LEN];

    // Bad magic at each of the four magic bytes.
    for (size_t i = 0; i < 4; i++) {
        gen_copy(buf);
        buf[i] = 'X';
        CHECK_EQ_U(crdt_validate(buf, GEN_LEN, NULL), CS_FAILURE);
    }

    // Bad versions.
    static const uint16_t bad_versions[] = {0, 1, 3, 0xffff};
    for (size_t i = 0; i < sizeof(bad_versions) / sizeof(bad_versions[0]); i++) {
        gen_copy(buf);
        put_u16le(buf + 4, bad_versions[i]);
        CHECK_EQ_U(crdt_validate(buf, GEN_LEN, NULL), CS_FAILURE);
    }

    // Flags bit0 is reflect, bit1 marks appended module metadata; both
    // reflect values are valid when metadata is present.
    gen_copy(buf);
    put_u16le(buf + 6, 2);
    CHECK_EQ_U(crdt_validate(buf, GEN_LEN, NULL), CS_OK);
    gen_copy(buf);
    put_u16le(buf + 6, 3);
    CHECK_EQ_U(crdt_validate(buf, GEN_LEN, NULL), CS_OK);
    gen_copy(buf);
    put_u16le(buf + 6, 4);
    CHECK_EQ_U(crdt_validate(buf, GEN_LEN, NULL), CS_FAILURE);

    // Oversized header counts (bounds enforced before allocation/loops).
    gen_copy(buf);
    put_u32le(buf + GEN_COUNTS_OFF + 0, 4097);
    CHECK_EQ_U(crdt_validate(buf, GEN_LEN, NULL), CS_FAILURE);
    gen_copy(buf);
    put_u32le(buf + GEN_COUNTS_OFF + 0, 0xffffffffU);
    CHECK_EQ_U(crdt_validate(buf, GEN_LEN, NULL), CS_FAILURE);
    gen_copy(buf);
    put_u32le(buf + GEN_COUNTS_OFF + 4, 1025);
    CHECK_EQ_U(crdt_validate(buf, GEN_LEN, NULL), CS_FAILURE);
    gen_copy(buf);
    put_u32le(buf + GEN_COUNTS_OFF + 8, 4097);
    CHECK_EQ_U(crdt_validate(buf, GEN_LEN, NULL), CS_FAILURE);
    gen_copy(buf);
    put_u32le(buf + GEN_COUNTS_OFF + 8, 0xffffffffU);
    CHECK_EQ_U(crdt_validate(buf, GEN_LEN, NULL), CS_FAILURE);

    // Counts that disagree with the actual payload must fail.
    gen_copy(buf);
    put_u32le(buf + GEN_COUNTS_OFF + 0, 18);
    CHECK_EQ_U(crdt_validate(buf, GEN_LEN, NULL), CS_FAILURE);
    gen_copy(buf);
    put_u32le(buf + GEN_COUNTS_OFF + 0, 20);
    CHECK_EQ_U(crdt_validate(buf, GEN_LEN, NULL), CS_FAILURE);
    gen_copy(buf);
    put_u32le(buf + GEN_COUNTS_OFF + 0, 0);
    CHECK_EQ_U(crdt_validate(buf, GEN_LEN, NULL), CS_FAILURE);
    gen_copy(buf);
    put_u32le(buf + GEN_COUNTS_OFF + 4, 0);
    CHECK_EQ_U(crdt_validate(buf, GEN_LEN, NULL), CS_FAILURE);
    gen_copy(buf);
    put_u32le(buf + GEN_COUNTS_OFF + 4, 2);
    CHECK_EQ_U(crdt_validate(buf, GEN_LEN, NULL), CS_FAILURE);
    gen_copy(buf);
    put_u32le(buf + GEN_COUNTS_OFF + 8, 0);
    CHECK_EQ_U(crdt_validate(buf, GEN_LEN, NULL), CS_FAILURE);
    gen_copy(buf);
    put_u32le(buf + GEN_COUNTS_OFF + 8, 2);
    CHECK_EQ_U(crdt_validate(buf, GEN_LEN, NULL), CS_FAILURE);

    // Schema hash field / payload mismatch.
    gen_copy(buf);
    buf[GEN_SCHEMA_HASH_OFF] ^= 0x01;
    CHECK_EQ_U(crdt_validate(buf, GEN_LEN, NULL), CS_FAILURE);
    gen_copy(buf);
    put_u64le(buf + GEN_SCHEMA_HASH_OFF, 0);
    CHECK_EQ_U(crdt_validate(buf, GEN_LEN, NULL), CS_FAILURE);
    gen_copy(buf);
    buf[GEN_TYPES_OFF] ^= 0x01;
    CHECK_EQ_U(crdt_validate(buf, GEN_LEN, NULL), CS_FAILURE);
    gen_copy(buf);
    buf[GEN_LEN - 1] ^= 0x01;
    CHECK_EQ_U(crdt_validate(buf, GEN_LEN, NULL), CS_FAILURE);
}

static void test_crdt_deep_mutation_errors(void)
{
    uint8_t buf[GEN_LEN];

    // All 17 primitive codes (0..16) are accepted; >16 is rejected.
    for (uint8_t prim = 0; prim <= 16; prim++) {
        gen_copy(buf);
        buf[GEN_TYPE0_PRIM_OFF] = prim;
        fix_gen_iface_hash(buf);
        fix_schema_hash(buf, GEN_LEN);
        CHECK_EQ_U(crdt_validate(buf, GEN_LEN, NULL), CS_OK);
    }
    gen_copy(buf);
    buf[GEN_TYPE0_PRIM_OFF] = 17;
    fix_schema_hash(buf, GEN_LEN);
    CHECK_EQ_U(crdt_validate(buf, GEN_LEN, NULL), CS_FAILURE);
    gen_copy(buf);
    buf[GEN_TYPE0_PRIM_OFF] = 0xff;
    fix_schema_hash(buf, GEN_LEN);
    CHECK_EQ_U(crdt_validate(buf, GEN_LEN, NULL), CS_FAILURE);

    // Malformed type kind.
    gen_copy(buf);
    buf[GEN_TYPE0_KIND_OFF] = 4;
    fix_schema_hash(buf, GEN_LEN);
    CHECK_EQ_U(crdt_validate(buf, GEN_LEN, NULL), CS_FAILURE);
    gen_copy(buf);
    buf[GEN_TYPE0_KIND_OFF] = 0xff;
    fix_schema_hash(buf, GEN_LEN);
    CHECK_EQ_U(crdt_validate(buf, GEN_LEN, NULL), CS_FAILURE);

    // Oversized member counts in type/interface/function bodies.
    gen_copy(buf);
    put_u32le(buf + GEN_TYPE12_STRUCT_NFIELDS_OFF, 4097);
    fix_schema_hash(buf, GEN_LEN);
    CHECK_EQ_U(crdt_validate(buf, GEN_LEN, NULL), CS_FAILURE);
    gen_copy(buf);
    put_u32le(buf + GEN_TYPE12_STRUCT_NFIELDS_OFF, 0xffffffffU);
    fix_schema_hash(buf, GEN_LEN);
    CHECK_EQ_U(crdt_validate(buf, GEN_LEN, NULL), CS_FAILURE);
    gen_copy(buf);
    put_u32le(buf + GEN_TYPE3_ENUM_NVAR_OFF, 4097);
    fix_schema_hash(buf, GEN_LEN);
    CHECK_EQ_U(crdt_validate(buf, GEN_LEN, NULL), CS_FAILURE);
    gen_copy(buf);
    put_u32le(buf + GEN_IFACE_NOPS_OFF, 4097);
    fix_schema_hash(buf, GEN_LEN);
    CHECK_EQ_U(crdt_validate(buf, GEN_LEN, NULL), CS_FAILURE);
    gen_copy(buf);
    put_u32le(buf + GEN_OP0_NPARAMS_OFF, 4097);
    fix_schema_hash(buf, GEN_LEN);
    CHECK_EQ_U(crdt_validate(buf, GEN_LEN, NULL), CS_FAILURE);
    gen_copy(buf);
    put_u32le(buf + GEN_FUNC_NPARAMS_OFF, 4097);
    fix_schema_hash(buf, GEN_LEN);
    CHECK_EQ_U(crdt_validate(buf, GEN_LEN, NULL), CS_FAILURE);

    // Bad enum has_payload flag (only 0/1 allowed).
    gen_copy(buf);
    buf[GEN_TYPE3_VARIANT0_HAS_OFF] = 2;
    fix_schema_hash(buf, GEN_LEN);
    CHECK_EQ_U(crdt_validate(buf, GEN_LEN, NULL), CS_FAILURE);
    gen_copy(buf);
    buf[GEN_TYPE3_VARIANT1_HAS_OFF] = 0xff;
    fix_schema_hash(buf, GEN_LEN);
    CHECK_EQ_U(crdt_validate(buf, GEN_LEN, NULL), CS_FAILURE);

    // Bad interface-op and function flags (only bit0 allowed).
    gen_copy(buf);
    buf[GEN_OP0_FLAGS_OFF] = 2;
    fix_schema_hash(buf, GEN_LEN);
    CHECK_EQ_U(crdt_validate(buf, GEN_LEN, NULL), CS_FAILURE);
    gen_copy(buf);
    buf[GEN_OP0_FLAGS_OFF] = 0xff;
    fix_schema_hash(buf, GEN_LEN);
    CHECK_EQ_U(crdt_validate(buf, GEN_LEN, NULL), CS_FAILURE);
    gen_copy(buf);
    buf[GEN_FUNC_FLAGS_OFF] = 2;
    fix_schema_hash(buf, GEN_LEN);
    CHECK_EQ_U(crdt_validate(buf, GEN_LEN, NULL), CS_FAILURE);
    gen_copy(buf);
    buf[GEN_FUNC_FLAGS_OFF] = 0xff;
    fix_schema_hash(buf, GEN_LEN);
    CHECK_EQ_U(crdt_validate(buf, GEN_LEN, NULL), CS_FAILURE);

    // Type id 0 and duplicate type ids.
    gen_copy(buf);
    put_u32le(buf + GEN_TYPE0_ID_OFF, 0);
    fix_schema_hash(buf, GEN_LEN);
    CHECK_EQ_U(crdt_validate(buf, GEN_LEN, NULL), CS_FAILURE);
    gen_copy(buf);
    memcpy(buf + GEN_TYPE1_ID_OFF, crdt_test_cardinal_types + GEN_TYPE0_ID_OFF, 4);
    fix_schema_hash(buf, GEN_LEN);
    CHECK_EQ_U(crdt_validate(buf, GEN_LEN, NULL), CS_FAILURE);

    // Invalid type references: struct fields, enum payload, interface params /
    // return, function return.
    gen_copy(buf);
    put_u32le(buf + GEN_TYPE12_FIELD0_TID_OFF, 0xdeadbeefU);
    fix_schema_hash(buf, GEN_LEN);
    CHECK_EQ_U(crdt_validate(buf, GEN_LEN, NULL), CS_FAILURE);
    gen_copy(buf);
    put_u32le(buf + GEN_TYPE12_FIELD1_TID_OFF, 0);
    fix_schema_hash(buf, GEN_LEN);
    CHECK_EQ_U(crdt_validate(buf, GEN_LEN, NULL), CS_FAILURE);
    gen_copy(buf);
    put_u32le(buf + GEN_TYPE3_VARIANT1_TID_OFF, 0xdeadbeefU);
    fix_schema_hash(buf, GEN_LEN);
    CHECK_EQ_U(crdt_validate(buf, GEN_LEN, NULL), CS_FAILURE);
    // Enum variant without payload may carry any payload_type_id (unused).
    gen_copy(buf);
    put_u32le(buf + GEN_TYPE3_VARIANT1_TID_OFF, 0xdeadbeefU);
    buf[GEN_TYPE3_VARIANT1_HAS_OFF] = 0;
    fix_gen_iface_hash(buf);
    fix_schema_hash(buf, GEN_LEN);
    CHECK_EQ_U(crdt_validate(buf, GEN_LEN, NULL), CS_OK);

    gen_copy(buf);
    put_u32le(buf + GEN_OP0_PARAM0_TID_OFF, 0xdeadbeefU);
    fix_gen_iface_hash(buf);
    fix_schema_hash(buf, GEN_LEN);
    CHECK_EQ_U(crdt_validate(buf, GEN_LEN, NULL), CS_FAILURE);
    gen_copy(buf);
    put_u32le(buf + GEN_OP0_RET_TID_OFF, 0xdeadbeefU);
    fix_gen_iface_hash(buf);
    fix_schema_hash(buf, GEN_LEN);
    CHECK_EQ_U(crdt_validate(buf, GEN_LEN, NULL), CS_FAILURE);
    gen_copy(buf);
    put_u32le(buf + GEN_FUNC_RET_TID_OFF, 0xdeadbeefU);
    fix_schema_hash(buf, GEN_LEN);
    CHECK_EQ_U(crdt_validate(buf, GEN_LEN, NULL), CS_FAILURE);

    // Bad string lengths (> MAX_STRING, huge, and <=MAX_STRING but truncated).
    gen_copy(buf);
    put_u32le(buf + GEN_TYPE0_NAME_LEN_OFF, 4097);
    fix_schema_hash(buf, GEN_LEN);
    CHECK_EQ_U(crdt_validate(buf, GEN_LEN, NULL), CS_FAILURE);
    gen_copy(buf);
    put_u32le(buf + GEN_TYPE0_NAME_LEN_OFF, 0xffffffffU);
    fix_schema_hash(buf, GEN_LEN);
    CHECK_EQ_U(crdt_validate(buf, GEN_LEN, NULL), CS_FAILURE);
    gen_copy(buf);
    put_u32le(buf + GEN_TYPE0_NAME_LEN_OFF, 4000);
    fix_schema_hash(buf, GEN_LEN);
    CHECK_EQ_U(crdt_validate(buf, GEN_LEN, NULL), CS_FAILURE);
    gen_copy(buf);
    put_u32le(buf + GEN_IFACE_NAME_LEN_OFF, 4097);
    fix_schema_hash(buf, GEN_LEN);
    CHECK_EQ_U(crdt_validate(buf, GEN_LEN, NULL), CS_FAILURE);
    gen_copy(buf);
    put_u32le(buf + GEN_OP0_PARAM0_NAME_LEN_OFF, 4097);
    fix_schema_hash(buf, GEN_LEN);
    CHECK_EQ_U(crdt_validate(buf, GEN_LEN, NULL), CS_FAILURE);
    gen_copy(buf);
    put_u32le(buf + GEN_FUNC_NAME_LEN_OFF, 4097);
    fix_schema_hash(buf, GEN_LEN);
    CHECK_EQ_U(crdt_validate(buf, GEN_LEN, NULL), CS_FAILURE);

    // Interface hash mismatch: stored hash tampered, or op/param body changed
    // with only the outer schema hash recomputed.
    gen_copy(buf);
    buf[GEN_IFACE_HASH_OFF] ^= 0x01;
    fix_schema_hash(buf, GEN_LEN);
    CHECK_EQ_U(crdt_validate(buf, GEN_LEN, NULL), CS_FAILURE);
    gen_copy(buf);
    buf[535] ^= 0x01; // op name "read"
    fix_schema_hash(buf, GEN_LEN);
    CHECK_EQ_U(crdt_validate(buf, GEN_LEN, NULL), CS_FAILURE);
    gen_copy(buf);
    buf[548] ^= 0x01; // param name "offset"
    fix_schema_hash(buf, GEN_LEN);
    CHECK_EQ_U(crdt_validate(buf, GEN_LEN, NULL), CS_FAILURE);

    // Descriptor strings are UTF-8; invalid UTF-8 must be rejected.
    gen_copy(buf);
    buf[36] = 0xff; // first byte of type name "bool"
    fix_schema_hash(buf, GEN_LEN);
    CHECK_EQ_U(crdt_validate(buf, GEN_LEN, NULL), CS_FAILURE);

    // Trailing bytes with a recomputed schema hash must be rejected.
    uint8_t ext[GEN_LEN + 8];
    memcpy(ext, crdt_test_cardinal_types, GEN_LEN);
    ext[GEN_LEN] = 0;
    fix_schema_hash(ext, GEN_LEN + 1);
    CHECK_EQ_U(crdt_validate(ext, GEN_LEN + 1, NULL), CS_FAILURE);
    memcpy(ext, crdt_test_cardinal_types, GEN_LEN);
    memset(ext + GEN_LEN, 0, 8);
    fix_schema_hash(ext, GEN_LEN + 8);
    CHECK_EQ_U(crdt_validate(ext, GEN_LEN + 8, NULL), CS_FAILURE);

    // Renaming the interface consistently updates its hash and lookup.
    gen_copy(buf);
    buf[518] = 'X'; // "Storage" -> "StoragX" (last char at 508+4+6)
    fix_gen_iface_hash(buf);
    fix_schema_hash(buf, GEN_LEN);
    CHECK_EQ_U(crdt_validate(buf, GEN_LEN, NULL), CS_OK);
    CHECK_EQ_U(crdt_find_interface(buf, GEN_LEN, "Storage", NULL, NULL),
               CS_DNE);
    uint64_t ihash = 0;
    uint32_t iops = 0;
    CHECK_EQ_U(crdt_find_interface(buf, GEN_LEN, "StoragX", &ihash, &iops),
               CS_OK);
    CHECK_EQ_U(iops, 3);
    CHECK(ihash != CRDT_TEST_IFACE_STORAGE_HASH);
}

static void test_crdt_custom_descriptor(void)
{
    uint8_t buf[2048];
    custom_offsets_t offs;
    size_t len = build_custom_descriptor(buf, &offs);
    uint64_t expected_ihash = test_fnv1a64_three(
        buf + GEN_HDR_LEN, offs.iface_start - GEN_HDR_LEN,
        buf + offs.iface_start, offs.iface_name_end - offs.iface_start,
        buf + offs.iface_ops_start, offs.iface_ops_end - offs.iface_ops_start);

    crdt_info_t info;
    CHECK_EQ_U(crdt_validate(buf, len, &info), CS_OK);
    CHECK_EQ_U(info.ntypes, 5);
    CHECK_EQ_U(info.ninterfaces, 1);
    CHECK_EQ_U(info.nfunctions, 2);
    CHECK_EQ_U(info.schema_hash,
               test_fnv1a64(buf + GEN_HDR_LEN, len - GEN_HDR_LEN));

    uint64_t ihash = 0;
    uint32_t iops = 0;
    CHECK_EQ_U(crdt_find_interface(buf, len, "Iface", &ihash, &iops), CS_OK);
    CHECK_EQ_U(ihash, expected_ihash);
    CHECK_EQ_U(iops, 2);
    CHECK_EQ_U(crdt_find_interface(buf, len, "Missing", NULL, NULL), CS_DNE);
    CHECK(crdt_interface_compatible(buf, len, buf, len, "Iface"));
    CHECK(!crdt_interface_compatible(buf, len, buf, len, "Missing"));

    // Invalid vec element type reference.
    uint8_t m[2048];
    memcpy(m, buf, len);
    put_u32le(m + offs.vec_elem, 0xdeadbeefU);
    fix_schema_hash(m, len);
    CHECK_EQ_U(crdt_validate(m, len, NULL), CS_FAILURE);
    memcpy(m, buf, len);
    put_u32le(m + offs.vec_elem, 0);
    fix_schema_hash(m, len);
    CHECK_EQ_U(crdt_validate(m, len, NULL), CS_FAILURE);

    // Bad extern module string length.
    memcpy(m, buf, len);
    put_u32le(m + offs.fn_ext_module_len, 4097);
    fix_schema_hash(m, len);
    CHECK_EQ_U(crdt_validate(m, len, NULL), CS_FAILURE);
    memcpy(m, buf, len);
    put_u32le(m + offs.fn_ext_module_len, 0xffffffffU);
    fix_schema_hash(m, len);
    CHECK_EQ_U(crdt_validate(m, len, NULL), CS_FAILURE);

    // Invalid function parameter type references (regular and extern).
    memcpy(m, buf, len);
    put_u32le(m + offs.fn_foo_param_tid, 0xdeadbeefU);
    fix_schema_hash(m, len);
    CHECK_EQ_U(crdt_validate(m, len, NULL), CS_FAILURE);
    memcpy(m, buf, len);
    put_u32le(m + offs.fn_ext_param_tid, 0);
    fix_schema_hash(m, len);
    CHECK_EQ_U(crdt_validate(m, len, NULL), CS_FAILURE);

    // Invalid interface param reference, isolated by fixing both hashes.
    memcpy(m, buf, len);
    put_u32le(m + offs.op_get_param_tid, 0xdeadbeefU);
    fix_custom_iface_hash(m, &offs);
    fix_schema_hash(m, len);
    CHECK_EQ_U(crdt_validate(m, len, NULL), CS_FAILURE);

    // Bad flags in custom interface op / function / enum variant.
    memcpy(m, buf, len);
    m[offs.op_get_flags] = 2;
    fix_custom_iface_hash(m, &offs);
    fix_schema_hash(m, len);
    CHECK_EQ_U(crdt_validate(m, len, NULL), CS_FAILURE);
    memcpy(m, buf, len);
    m[offs.fn_ext_flags] = 2;
    fix_schema_hash(m, len);
    CHECK_EQ_U(crdt_validate(m, len, NULL), CS_FAILURE);
    memcpy(m, buf, len);
    m[offs.enum_variant_b_has] = 2;
    fix_schema_hash(m, len);
    CHECK_EQ_U(crdt_validate(m, len, NULL), CS_FAILURE);

    // Oversized interface op count and function param count.
    memcpy(m, buf, len);
    put_u32le(m + offs.iface_nops, 4097);
    fix_schema_hash(m, len);
    CHECK_EQ_U(crdt_validate(m, len, NULL), CS_FAILURE);
    memcpy(m, buf, len);
    put_u32le(m + offs.fn_foo_nparams, 4097);
    fix_schema_hash(m, len);
    CHECK_EQ_U(crdt_validate(m, len, NULL), CS_FAILURE);

    // Changing a function param type (outside interface body) keeps the
    // interface compatible while changing the overall schema hash.
    memcpy(m, buf, len);
    put_u32le(m + offs.fn_foo_param_tid, 2);
    fix_schema_hash(m, len);
    crdt_info_t changed;
    CHECK_EQ_U(crdt_validate(m, len, &changed), CS_OK);
    CHECK(changed.schema_hash != info.schema_hash);
    CHECK(crdt_interface_compatible(buf, len, m, len, "Iface"));
}

static void test_crdt_empty_descriptor(void)
{
    uint8_t empty[GEN_HDR_LEN];
    memcpy(empty, "CRDT", 4);
    put_u16le(empty + 4, 2);
    put_u16le(empty + 6, 1);
    put_u64le(empty + 8, 0xCBF29CE484222325ULL); // FNV-1a64 of empty payload
    put_u32le(empty + 16, 0);
    put_u32le(empty + 20, 0);
    put_u32le(empty + 24, 0);

    crdt_info_t info;
    CHECK_EQ_U(crdt_validate(empty, sizeof(empty), &info), CS_OK);
    CHECK_EQ_U(info.schema_hash, 0xCBF29CE484222325ULL);
    CHECK_EQ_U(info.ntypes, 0);
    CHECK_EQ_U(info.ninterfaces, 0);
    CHECK_EQ_U(info.nfunctions, 0);
    CHECK_EQ_U(crdt_find_interface(empty, sizeof(empty), "Storage",
                                   NULL, NULL), CS_DNE);
    CHECK(!crdt_interface_compatible(empty, sizeof(empty),
                                     empty, sizeof(empty), "Storage"));

    put_u64le(empty + 8, 0);
    CHECK_EQ_U(crdt_validate(empty, sizeof(empty), NULL), CS_FAILURE);
}

void test_crdt(void)
{
    test_crdt_valid_and_interfaces();
    test_crdt_null_and_truncation();
    test_crdt_header_errors();
    test_crdt_deep_mutation_errors();
    test_crdt_custom_descriptor();
    test_crdt_empty_descriptor();
}
