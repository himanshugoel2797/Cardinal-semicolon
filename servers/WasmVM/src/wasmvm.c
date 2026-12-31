// Copyright (c) 2026 Himanshu Goel
// MIT License
//
// WasmVM: compact WebAssembly MVP-subset interpreter (i32/i64, control flow,
// calls, linear memory, globals, tables). Written for Cardinal's on-device
// experiments: host Clang emits wasm32; this interpreter runs it in-OS.

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <types.h>

#include "wasmvm.h"

#define WASM_PAGE 65536u
#define WASM_INVALID 0xFFFFFFFFu
#define WASM_MAX_DEPTH 128

typedef struct {
    uint32_t nparams;
    uint32_t nresults;
    uint8_t params[16];
    uint8_t results[4];
} wasm_type_t;

typedef struct {
    uint32_t type_idx;
    const uint8_t *code;
    uint32_t code_len;
    uint32_t nlocals;
    uint8_t *local_types;
    uint32_t *match_end;
    uint32_t *match_else;
    int is_import;
    wasm_host_fn host_fn;
    void *host_ctx;
} wasm_func_t;

typedef struct {
    char *module;
    char *name;
    uint32_t type_idx;
    wasm_host_fn fn;
    void *ctx;
} wasm_import_t;

typedef struct {
    char *name;
    uint8_t kind;
    uint32_t index;
} wasm_export_t;

typedef struct {
    uint8_t type;
    uint8_t mut;
    uint64_t val;
} wasm_global_t;

enum { CTRL_BLOCK = 1, CTRL_LOOP = 2, CTRL_IF = 3 };

typedef struct {
    uint8_t kind;
    uint32_t start_pc;
    uint32_t end_pc;
    uint32_t else_pc;
    uint32_t stack_height;
    uint32_t result_arity;
} wasm_ctrl_t;

struct wasm_module {
    uint8_t *bytes;
    size_t len;

    wasm_type_t *types;
    uint32_t ntypes;

    wasm_func_t *funcs;
    uint32_t nfuncs;
    wasm_import_t *imports;
    uint32_t nimports; // imported functions, indices 0..nimports-1

    uint32_t *table;
    uint32_t table_size;

    uint8_t *mem;
    uint32_t mem_pages;
    uint32_t mem_max_pages;

    wasm_global_t *globals;
    uint32_t nglobals;

    wasm_export_t *exports;
    uint32_t nexports;

    int has_start;
    uint32_t start;

    // Runtime stacks shared across nested calls.
    uint64_t *vstack;
    uint32_t vsp;
    uint32_t vcap;
    uint64_t *lstack;
    uint32_t lsp;
    uint32_t lcap;
    wasm_ctrl_t *cstack;
    uint32_t csp;
    uint32_t ccap;
};

static int wasm_call_index(wasm_module_t *m, uint32_t fidx,
                           const uint64_t *args, int nargs, uint64_t *result);

// ---------------------------------------------------------------------------
// Binary reader
// ---------------------------------------------------------------------------

typedef struct {
    const uint8_t *p;
    size_t len;
    size_t off;
    int err;
} rd_t;

static uint8_t rd_u8(rd_t *r)
{
    if (r->err || r->off >= r->len) {
        r->err = 1;
        return 0;
    }
    return r->p[r->off++];
}

static uint32_t rd_u32(rd_t *r)
{
    uint32_t res = 0;
    int shift = 0;
    for (int i = 0; i < 5; i++) {
        uint8_t b = rd_u8(r);
        if (r->err) return 0;
        res |= (uint32_t)(b & 0x7f) << shift;
        if ((b & 0x80) == 0)
            return res;
        shift += 7;
    }
    r->err = 1;
    return 0;
}

static int64_t rd_sleb(rd_t *r, int bits)
{
    uint64_t res = 0;
    int shift = 0;
    uint8_t b = 0;
    for (int i = 0; i < 10; i++) {
        b = rd_u8(r);
        if (r->err) return 0;
        if (shift < 64)
            res |= (uint64_t)(b & 0x7f) << shift;
        shift += 7;
        if ((b & 0x80) == 0)
            break;
        if (i == 9) {
            r->err = 1;
            return 0;
        }
    }
    if (shift < 64 && (b & 0x40))
        res |= ~(uint64_t)0 << shift;
    if (bits == 32)
        return (int32_t)(uint32_t)res;
    return (int64_t)res;
}

static void rd_skip(rd_t *r, size_t n)
{
    if (r->err || n > r->len - r->off) {
        r->err = 1;
        return;
    }
    r->off += n;
}

static char *rd_name(rd_t *r)
{
    uint32_t n = rd_u32(r);
    if (r->err || n > r->len - r->off) {
        r->err = 1;
        return NULL;
    }
    char *s = (char *)malloc((size_t)n + 1);
    if (s == NULL) {
        r->err = 1;
        return NULL;
    }
    for (uint32_t i = 0; i < n; i++)
        s[i] = (char)r->p[r->off + i];
    s[n] = 0;
    r->off += n;
    return s;
}

// Instruction stream readers (bounded by code_len).
static int c_u32(const uint8_t *c, uint32_t len, uint32_t *pc, uint32_t *out)
{
    uint32_t res = 0;
    int shift = 0;
    for (int i = 0; i < 5; i++) {
        if (*pc >= len) return -1;
        uint8_t b = c[(*pc)++];
        res |= (uint32_t)(b & 0x7f) << shift;
        if ((b & 0x80) == 0) {
            *out = res;
            return 0;
        }
        shift += 7;
    }
    return -1;
}

static int c_sleb(const uint8_t *c, uint32_t len, uint32_t *pc, int bits, int64_t *out)
{
    uint64_t res = 0;
    int shift = 0;
    uint8_t b = 0;
    for (int i = 0; i < 10; i++) {
        if (*pc >= len) return -1;
        b = c[(*pc)++];
        if (shift < 64)
            res |= (uint64_t)(b & 0x7f) << shift;
        shift += 7;
        if ((b & 0x80) == 0)
            break;
        if (i == 9) return -1;
    }
    if (shift < 64 && (b & 0x40))
        res |= ~(uint64_t)0 << shift;
    *out = (bits == 32) ? (int64_t)(int32_t)(uint32_t)res : (int64_t)res;
    return 0;
}

// Scan one instruction starting at pc (pointing at the opcode). Returns 0 and
// sets *next, or -1 on malformed/unsupported instruction.
static int scan_one(const uint8_t *c, uint32_t len, uint32_t pc, uint32_t *next)
{
    if (pc >= len) return -1;
    uint8_t op = c[pc++];
    uint32_t tmp;
    int64_t stmp;
    switch (op) {
    case 0x02: case 0x03: case 0x04: { // block/loop/if: blocktype
        if (pc >= len) return -1;
        uint8_t b = c[pc];
        if (b == 0x40 || b == 0x7f || b == 0x7e || b == 0x7d || b == 0x7c) {
            pc++;
        } else {
            if (c_sleb(c, len, &pc, 33, &stmp) != 0) return -1;
        }
        break;
    }
    case 0x0c: case 0x0d: case 0x10: case 0x20: case 0x21: case 0x22:
    case 0x23: case 0x24:
        if (c_u32(c, len, &pc, &tmp) != 0) return -1;
        break;
    case 0x0e: { // br_table
        uint32_t n;
        if (c_u32(c, len, &pc, &n) != 0) return -1;
        for (uint32_t i = 0; i <= n; i++)
            if (c_u32(c, len, &pc, &tmp) != 0) return -1;
        break;
    }
    case 0x11: // call_indirect
        if (c_u32(c, len, &pc, &tmp) != 0) return -1;
        if (c_u32(c, len, &pc, &tmp) != 0) return -1;
        break;
    case 0x28: case 0x29: case 0x2a: case 0x2b: case 0x2c: case 0x2d:
    case 0x2e: case 0x2f: case 0x30: case 0x31: case 0x32: case 0x33:
    case 0x34: case 0x35: case 0x36: case 0x37: case 0x38: case 0x39:
    case 0x3a: case 0x3b: case 0x3c: case 0x3d: case 0x3e:
        if (c_u32(c, len, &pc, &tmp) != 0) return -1; // align
        if (c_u32(c, len, &pc, &tmp) != 0) return -1; // offset
        break;
    case 0x3f: case 0x40: // memory.size / memory.grow (reserved 0x00)
        if (c_u32(c, len, &pc, &tmp) != 0) return -1;
        break;
    case 0x41: // i32.const
        if (c_sleb(c, len, &pc, 32, &stmp) != 0) return -1;
        break;
    case 0x42: // i64.const
        if (c_sleb(c, len, &pc, 64, &stmp) != 0) return -1;
        break;
    case 0x43: // f32.const
        if (pc + 4 > len) return -1;
        pc += 4;
        break;
    case 0x44: // f64.const
        if (pc + 8 > len) return -1;
        pc += 8;
        break;
    case 0x05: case 0x0b: case 0x00: case 0x01: case 0x0f: case 0x1a: case 0x1b:
    case 0x45: case 0x46: case 0x47: case 0x48: case 0x49: case 0x4a:
    case 0x4b: case 0x4c: case 0x4d: case 0x4e: case 0x4f:
    case 0x50: case 0x51: case 0x52: case 0x53: case 0x54: case 0x55:
    case 0x56: case 0x57: case 0x58: case 0x59: case 0x5a:
    case 0x67: case 0x68: case 0x69: case 0x6a: case 0x6b: case 0x6c:
    case 0x6d: case 0x6e: case 0x6f: case 0x70: case 0x71: case 0x72:
    case 0x73: case 0x74: case 0x75: case 0x76: case 0x77: case 0x78:
    case 0x79: case 0x7a: case 0x7b: case 0x7c: case 0x7d: case 0x7e:
    case 0x7f: case 0x80: case 0x81: case 0x82: case 0x83: case 0x84:
    case 0x85: case 0x86: case 0x87: case 0x88: case 0x89: case 0x8a:
    case 0xa7: case 0xac: case 0xad:
    case 0xc0: case 0xc1: case 0xc2: case 0xc3: case 0xc4:
        break;
    default:
        return -1;
    }
    *next = pc;
    return 0;
}

static int build_match(wasm_func_t *f)
{
    uint32_t len = f->code_len;
    f->match_end = (uint32_t *)malloc((size_t)(len ? len : 1) * sizeof(uint32_t));
    f->match_else = (uint32_t *)malloc((size_t)(len ? len : 1) * sizeof(uint32_t));
    uint32_t *stack = (uint32_t *)malloc((size_t)(len ? len : 1) * sizeof(uint32_t));
    if (f->match_end == NULL || f->match_else == NULL || stack == NULL) {
        free(stack);
        return -1;
    }
    for (uint32_t i = 0; i < len; i++) {
        f->match_end[i] = WASM_INVALID;
        f->match_else[i] = WASM_INVALID;
    }
    uint32_t sp = 0;
    uint32_t pc = 0;
    while (pc < len) {
        uint32_t op_pc = pc;
        uint8_t op = f->code[pc];
        if (op == 0x02 || op == 0x03 || op == 0x04) {
            uint32_t next = 0;
            if (scan_one(f->code, len, pc, &next) != 0) { free(stack); return -1; }
            stack[sp++] = op_pc;
            pc = next;
        } else if (op == 0x05) {
            if (sp == 0) { free(stack); return -1; }
            uint32_t top = stack[sp - 1];
            f->match_else[top] = op_pc;
            pc++;
        } else if (op == 0x0b) {
            if (sp > 0) {
                uint32_t top = stack[--sp];
                f->match_end[top] = op_pc;
                if (f->match_else[top] != WASM_INVALID)
                    f->match_end[f->match_else[top]] = op_pc;
            }
            pc++;
        } else {
            uint32_t next = 0;
            if (scan_one(f->code, len, pc, &next) != 0) { free(stack); return -1; }
            pc = next;
        }
    }
    free(stack);
    return sp == 0 ? 0 : -1;
}

static int parse_init_expr(rd_t *r, wasm_module_t *m, uint64_t *out)
{
    uint8_t op = rd_u8(r);
    if (r->err) return -1;
    if (op == 0x41) {
        *out = (uint32_t)(int32_t)rd_sleb(r, 32);
    } else if (op == 0x42) {
        *out = (uint64_t)rd_sleb(r, 64);
    } else if (op == 0x23) {
        uint32_t idx = rd_u32(r);
        if (r->err || idx >= m->nglobals) return -1;
        *out = m->globals[idx].val;
    } else {
        return -1;
    }
    if (rd_u8(r) != 0x0b || r->err) return -1;
    return 0;
}

// Parse blocktype at *pc; returns result arity (and rejects type-index forms
// with params, which are not needed for MVP C output).
static int parse_blocktype(wasm_module_t *m, const uint8_t *c, uint32_t len,
                           uint32_t *pc, uint32_t *arity)
{
    if (*pc >= len) return -1;
    uint8_t b = c[*pc];
    if (b == 0x40) { (*pc)++; *arity = 0; return 0; }
    if (b == 0x7f || b == 0x7e || b == 0x7d || b == 0x7c) { (*pc)++; *arity = 1; return 0; }
    int64_t idx = 0;
    if (c_sleb(c, len, pc, 33, &idx) != 0) return -1;
    if (idx < 0 || (uint32_t)idx >= m->ntypes) return -1;
    wasm_type_t *t = &m->types[(uint32_t)idx];
    if (t->nparams != 0) return -1;
    *arity = t->nresults;
    return 0;
}

// ---------------------------------------------------------------------------
// Module loading
// ---------------------------------------------------------------------------

static int parse_type_section(rd_t *s, wasm_module_t *m)
{
    uint32_t n = rd_u32(s);
    if (s->err || n > 4096) return -1;
    m->types = (wasm_type_t *)malloc((size_t)(n ? n : 1) * sizeof(wasm_type_t));
    if (m->types == NULL) return -1;
    m->ntypes = n;
    for (uint32_t i = 0; i < n; i++) {
        uint8_t form = rd_u8(s);
        if (form != 0x60) return -1;
        wasm_type_t *t = &m->types[i];
        memset(t, 0, sizeof(*t));
        t->nparams = rd_u32(s);
        if (t->nparams > 16) return -1;
        for (uint32_t j = 0; j < t->nparams; j++)
            t->params[j] = rd_u8(s);
        t->nresults = rd_u32(s);
        if (t->nresults > 4) return -1;
        for (uint32_t j = 0; j < t->nresults; j++)
            t->results[j] = rd_u8(s);
        if (s->err) return -1;
    }
    return 0;
}

static int parse_import_section(rd_t *s, wasm_module_t *m,
                                const wasm_host_import_t *imports,
                                uint32_t nimports)
{
    uint32_t n = rd_u32(s);
    if (s->err || n > 256) return -1;
    m->imports = (wasm_import_t *)malloc((size_t)(n ? n : 1) * sizeof(wasm_import_t));
    if (m->imports == NULL) return -1;
    memset(m->imports, 0, (size_t)(n ? n : 1) * sizeof(wasm_import_t));
    m->nimports = n;
    for (uint32_t i = 0; i < n; i++) {
        m->imports[i].module = rd_name(s);
        m->imports[i].name = rd_name(s);
        uint8_t kind = rd_u8(s);
        if (s->err) return -1;
        if (kind != 0) return -1; // only function imports are supported
        m->imports[i].type_idx = rd_u32(s);
        if (s->err || m->imports[i].type_idx >= m->ntypes) return -1;
        int found = 0;
        for (uint32_t j = 0; j < nimports; j++) {
            if (imports != NULL && imports[j].module != NULL &&
                imports[j].name != NULL &&
                strcmp(imports[j].module, m->imports[i].module) == 0 &&
                strcmp(imports[j].name, m->imports[i].name) == 0 &&
                imports[j].fn != NULL) {
                m->imports[i].fn = imports[j].fn;
                m->imports[i].ctx = imports[j].ctx;
                found = 1;
                break;
            }
        }
        if (!found)
            return -1;
    }
    return 0;
}

static int parse_function_section(rd_t *s, wasm_module_t *m)
{
    uint32_t n = rd_u32(s);
    if (s->err || n > 4096 || m->nimports > 4096 - n) return -1;
    uint32_t total = m->nimports + n;
    m->funcs = (wasm_func_t *)malloc((size_t)(total ? total : 1) * sizeof(wasm_func_t));
    if (m->funcs == NULL) return -1;
    memset(m->funcs, 0, (size_t)(total ? total : 1) * sizeof(wasm_func_t));
    m->nfuncs = total;
    for (uint32_t i = 0; i < m->nimports; i++) {
        m->funcs[i].type_idx = m->imports[i].type_idx;
        m->funcs[i].is_import = 1;
        m->funcs[i].host_fn = m->imports[i].fn;
        m->funcs[i].host_ctx = m->imports[i].ctx;
    }
    for (uint32_t i = 0; i < n; i++) {
        wasm_func_t *f = &m->funcs[m->nimports + i];
        f->type_idx = rd_u32(s);
        if (s->err || f->type_idx >= m->ntypes) return -1;
        f->match_end = NULL;
    }
    return 0;
}

static int parse_table_section(rd_t *s, wasm_module_t *m)
{
    uint32_t n = rd_u32(s);
    if (s->err) return -1;
    for (uint32_t i = 0; i < n; i++) {
        uint8_t elem = rd_u8(s);
        if (elem != 0x70) return -1;
        uint32_t flags = rd_u32(s);
        uint32_t min = rd_u32(s);
        uint32_t max = min;
        if (flags & 1) max = rd_u32(s);
        if (s->err) return -1;
        if (i == 0) {
            m->table = (uint32_t *)malloc((size_t)(min ? min : 1) * sizeof(uint32_t));
            if (m->table == NULL) return -1;
            for (uint32_t j = 0; j < min; j++) m->table[j] = 0;
            m->table_size = min;
        }
        (void)max;
    }
    return 0;
}

static int parse_memory_section(rd_t *s, wasm_module_t *m)
{
    uint32_t n = rd_u32(s);
    if (s->err) return -1;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t flags = rd_u32(s);
        uint32_t min = rd_u32(s);
        uint32_t max = 65535;
        if (flags & 1) max = rd_u32(s);
        if (s->err) return -1;
        if (i == 0) {
            if (min > 1024) return -1; // sanity cap for an in-OS VM
            m->mem = (uint8_t *)malloc((size_t)min * WASM_PAGE);
            if (m->mem == NULL) return -1;
            memset(m->mem, 0, (size_t)min * WASM_PAGE);
            m->mem_pages = min;
            m->mem_max_pages = max;
        }
    }
    return 0;
}

static int parse_global_section(rd_t *s, wasm_module_t *m)
{
    uint32_t n = rd_u32(s);
    if (s->err || n > 4096) return -1;
    m->globals = (wasm_global_t *)malloc((size_t)(n ? n : 1) * sizeof(wasm_global_t));
    if (m->globals == NULL) return -1;
    memset(m->globals, 0, (size_t)(n ? n : 1) * sizeof(wasm_global_t));
    for (uint32_t i = 0; i < n; i++) {
        m->globals[i].type = rd_u8(s);
        m->globals[i].mut = rd_u8(s);
        uint64_t v = 0;
        if (parse_init_expr(s, m, &v) != 0) return -1;
        m->globals[i].val = v;
        if (s->err) return -1;
    }
    m->nglobals = n;
    return 0;
}

static int parse_export_section(rd_t *s, wasm_module_t *m)
{
    uint32_t n = rd_u32(s);
    if (s->err || n > 4096) return -1;
    m->exports = (wasm_export_t *)malloc((size_t)(n ? n : 1) * sizeof(wasm_export_t));
    if (m->exports == NULL) return -1;
    memset(m->exports, 0, (size_t)(n ? n : 1) * sizeof(wasm_export_t));
    m->nexports = n;
    for (uint32_t i = 0; i < n; i++) {
        m->exports[i].name = rd_name(s);
        m->exports[i].kind = rd_u8(s);
        m->exports[i].index = rd_u32(s);
        if (s->err) return -1;
    }
    return 0;
}

static int parse_element_section(rd_t *s, wasm_module_t *m)
{
    uint32_t n = rd_u32(s);
    if (s->err) return -1;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t flags = rd_u32(s);
        if (s->err) return -1;
        if (flags == 0) {
            uint64_t off = 0;
            if (parse_init_expr(s, m, &off) != 0) return -1;
            uint32_t cnt = rd_u32(s);
            if (s->err || cnt > 65536) return -1;
            for (uint32_t j = 0; j < cnt; j++) {
                uint32_t fi = rd_u32(s);
                if (s->err) return -1;
                if ((uint64_t)j + off < m->table_size)
                    m->table[j + (uint32_t)off] = fi;
            }
        } else if (flags == 1) {
            uint8_t elemkind = rd_u8(s);
            (void)elemkind;
            uint32_t cnt = rd_u32(s);
            if (s->err || cnt > 65536) return -1;
            for (uint32_t j = 0; j < cnt; j++) {
                uint32_t fi = rd_u32(s);
                (void)fi;
                if (s->err) return -1;
            }
        } else if (flags == 2) {
            uint32_t tidx = rd_u32(s);
            uint64_t off = 0;
            if (parse_init_expr(s, m, &off) != 0) return -1;
            uint8_t elemkind = rd_u8(s);
            (void)elemkind;
            uint32_t cnt = rd_u32(s);
            if (s->err || cnt > 65536) return -1;
            for (uint32_t j = 0; j < cnt; j++) {
                uint32_t fi = rd_u32(s);
                if (s->err) return -1;
                if (tidx == 0 && (uint64_t)j + off < m->table_size)
                    m->table[j + (uint32_t)off] = fi;
            }
        } else {
            return -1;
        }
    }
    return 0;
}

static int parse_code_section(rd_t *s, wasm_module_t *m)
{
    uint32_t n = rd_u32(s);
    if (s->err || n != m->nfuncs - m->nimports) return -1;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t body_size = rd_u32(s);
        if (s->err || body_size > s->len - s->off) return -1;
        size_t body_start = s->off;
        size_t body_end = body_start + body_size;
        rd_t b;
        b.p = s->p + body_start;
        b.len = body_size;
        b.off = 0;
        b.err = 0;
        uint32_t ngroups = rd_u32(&b);
        if (b.err || ngroups > 4096) return -1;
        uint32_t nlocals = 0;
        // First pass to count locals.
        size_t save = b.off;
        for (uint32_t g = 0; g < ngroups; g++) {
            uint32_t cnt = rd_u32(&b);
            uint8_t ty = rd_u8(&b);
            (void)ty;
            if (b.err || cnt > 65536 || nlocals > 65536 - cnt) return -1;
            nlocals += cnt;
        }
        if (b.err) return -1;
        b.off = save;
        wasm_func_t *f = &m->funcs[m->nimports + i];
        f->nlocals = nlocals;
        f->local_types = NULL;
        if (nlocals > 0) {
            f->local_types = (uint8_t *)malloc(nlocals);
            if (f->local_types == NULL) return -1;
            uint32_t li = 0;
            for (uint32_t g = 0; g < ngroups; g++) {
                uint32_t cnt = rd_u32(&b);
                uint8_t ty = rd_u8(&b);
                for (uint32_t k = 0; k < cnt; k++)
                    f->local_types[li++] = ty;
            }
        }
        f->code = b.p + b.off;
        f->code_len = (uint32_t)(body_size - b.off);
        if (build_match(f) != 0) return -1;
        s->off = body_end;
    }
    return 0;
}

static int parse_data_section(rd_t *s, wasm_module_t *m)
{
    uint32_t n = rd_u32(s);
    if (s->err) return -1;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t flags = rd_u32(s);
        if (s->err) return -1;
        uint64_t off = 0;
        uint32_t memidx = 0;
        if (flags == 0) {
            if (parse_init_expr(s, m, &off) != 0) return -1;
        } else if (flags == 1) {
            // passive segment: skip
            uint32_t sz = rd_u32(s);
            if (s->err || sz > s->len - s->off) return -1;
            s->off += sz;
            continue;
        } else if (flags == 2) {
            memidx = rd_u32(s);
            if (parse_init_expr(s, m, &off) != 0) return -1;
        } else {
            return -1;
        }
        uint32_t sz = rd_u32(s);
        if (s->err || sz > s->len - s->off) return -1;
        if (memidx == 0 && m->mem != NULL) {
            uint64_t mem_len = (uint64_t)m->mem_pages * WASM_PAGE;
            if (off <= mem_len && sz <= mem_len - off)
                memcpy(m->mem + off, s->p + s->off, sz);
        }
        s->off += sz;
    }
    return 0;
}

int wasm_load_ex(const uint8_t *bytes, size_t len,
                 const wasm_host_import_t *imports, uint32_t nimports,
                 wasm_module_t **out)
{
    if (bytes == NULL || out == NULL || len < 8)
        return -1;
    *out = NULL;
    wasm_module_t *m = (wasm_module_t *)malloc(sizeof(wasm_module_t));
    if (m == NULL) return -1;
    memset(m, 0, sizeof(*m));
    m->bytes = (uint8_t *)malloc(len);
    if (m->bytes == NULL) { free(m); return -1; }
    memcpy(m->bytes, bytes, len);
    m->len = len;

    rd_t r;
    r.p = m->bytes; r.len = len; r.off = 0; r.err = 0;
    if (rd_u8(&r) != 0x00 || rd_u8(&r) != 'a' || rd_u8(&r) != 's' || rd_u8(&r) != 'm') goto fail;
    {
        uint32_t ver = 0;
        for (int i = 0; i < 4; i++)
            ver |= (uint32_t)rd_u8(&r) << (8 * i);
        if (r.err || ver != 1) goto fail;
    }

    while (r.off < r.len) {
        uint8_t id = rd_u8(&r);
        uint32_t size = rd_u32(&r);
        if (r.err || size > r.len - r.off) goto fail;
        rd_t s;
        s.p = r.p + r.off;
        s.len = size;
        s.off = 0;
        s.err = 0;
        r.off += size;

        switch (id) {
        case 0: break; // custom
        case 1: if (parse_type_section(&s, m) != 0) goto fail; break;
        case 2:
            if (parse_import_section(&s, m, imports, nimports) != 0)
                goto fail;
            break;
        case 3: if (parse_function_section(&s, m) != 0) goto fail; break;
        case 4: if (parse_table_section(&s, m) != 0) goto fail; break;
        case 5: if (parse_memory_section(&s, m) != 0) goto fail; break;
        case 6: if (parse_global_section(&s, m) != 0) goto fail; break;
        case 7: if (parse_export_section(&s, m) != 0) goto fail; break;
        case 8: m->start = rd_u32(&s); m->has_start = 1; break;
        case 9: if (parse_element_section(&s, m) != 0) goto fail; break;
        case 10: if (parse_code_section(&s, m) != 0) goto fail; break;
        case 11: if (parse_data_section(&s, m) != 0) goto fail; break;
        case 12: break; // data count
        default: goto fail;
        }
        if (s.err) goto fail;
    }

    // Runtime stacks.
    m->vcap = 2048;
    m->lcap = 4096;
    m->ccap = 512;
    m->vstack = (uint64_t *)malloc((size_t)m->vcap * sizeof(uint64_t));
    m->lstack = (uint64_t *)malloc((size_t)m->lcap * sizeof(uint64_t));
    m->cstack = (wasm_ctrl_t *)malloc((size_t)m->ccap * sizeof(wasm_ctrl_t));
    if (m->vstack == NULL || m->lstack == NULL || m->cstack == NULL) goto fail;

    if (m->has_start) {
        if (m->start >= m->nfuncs) goto fail;
        uint64_t res = 0;
        if (wasm_call_index(m, m->start, NULL, 0, &res) != 0) goto fail;
    }

    *out = m;
    return 0;

fail:
    wasm_free(m);
    return -1;
}

int wasm_load(const uint8_t *bytes, size_t len, wasm_module_t **out)
{
    return wasm_load_ex(bytes, len, NULL, 0, out);
}

static int wasm_call_index(wasm_module_t *m, uint32_t fidx,
                           const uint64_t *args, int nargs, uint64_t *result);

// ---------------------------------------------------------------------------
// Interpreter
// ---------------------------------------------------------------------------

static int wpush(wasm_module_t *m, uint64_t v)
{
    if (m->vsp >= m->vcap)
        return -1;
    m->vstack[m->vsp++] = v;
    return 0;
}

static int wpop(wasm_module_t *m, uint64_t *out)
{
    if (m->vsp == 0)
        return -1;
    *out = m->vstack[--m->vsp];
    return 0;
}

static int do_branch(wasm_module_t *m, uint32_t depth, uint32_t base_c,
                     uint32_t *new_pc, int *func_return)
{
    if (depth >= m->csp - base_c) {
        *func_return = 1;
        return 0;
    }
    uint32_t target = m->csp - 1 - depth;
    wasm_ctrl_t *fr = &m->cstack[target];
    uint32_t arity = (fr->kind == CTRL_LOOP) ? 0 : fr->result_arity;
    uint64_t tmp[4];
    if (arity > 4)
        return -1;
    if (m->vsp - fr->stack_height < arity)
        return -1;
    for (uint32_t i = 0; i < arity; i++)
        tmp[i] = m->vstack[m->vsp - arity + i];
    m->vsp = fr->stack_height;
    for (uint32_t i = 0; i < arity; i++)
        if (wpush(m, tmp[i]) != 0)
            return -1;
    if (fr->kind == CTRL_LOOP) {
        *new_pc = fr->start_pc;
        m->csp = target + 1;
    } else {
        *new_pc = fr->end_pc + 1;
        m->csp = target;
    }
    *func_return = 0;
    return 0;
}

static int exec_func(wasm_module_t *m, uint32_t fidx, const uint64_t *args,
                     int nargs, uint64_t *res, int depth);
static int do_call(wasm_module_t *m, uint32_t fidx, int depth);

static uint64_t rotl32(uint32_t x, uint32_t n) { n &= 31; return n ? ((x << n) | (x >> (32 - n))) : x; }
static uint64_t rotr32(uint32_t x, uint32_t n) { n &= 31; return n ? ((x >> n) | (x << (32 - n))) : x; }
static uint64_t rotl64(uint64_t x, uint32_t n) { n &= 63; return n ? ((x << n) | (x >> (64 - n))) : x; }
static uint64_t rotr64(uint64_t x, uint32_t n) { n &= 63; return n ? ((x >> n) | (x << (64 - n))) : x; }

static int exec_func(wasm_module_t *m, uint32_t fidx, const uint64_t *args,
                     int nargs, uint64_t *res, int depth)
{
    if (depth > WASM_MAX_DEPTH || fidx >= m->nfuncs)
        return -1;
    wasm_func_t *f = &m->funcs[fidx];
    wasm_type_t *ty = &m->types[f->type_idx];
    if ((uint32_t)nargs != ty->nparams)
        return -1;

    if (f->is_import) {
        if (f->host_fn == NULL)
            return -1;
        uint64_t hres[4] = {0, 0, 0, 0};
        if (f->host_fn(f->host_ctx, args, ty->nparams, hres) != 0)
            return -1;
        if (res != NULL) {
            for (uint32_t i = 0; i < ty->nresults; i++)
                res[i] = hres[i];
        }
        return 0;
    }

    uint32_t base_v = m->vsp;
    uint32_t base_l = m->lsp;
    uint32_t base_c = m->csp;
    uint32_t nloc = ty->nparams + f->nlocals;
    if (nloc > 256 || m->lsp + nloc > m->lcap)
        return -1;
    uint64_t *locals = m->lstack + m->lsp;
    m->lsp += nloc;
    for (uint32_t i = 0; i < nloc; i++)
        locals[i] = 0;
    for (uint32_t i = 0; i < ty->nparams; i++)
        locals[i] = args[i];

    const uint8_t *code = f->code;
    uint32_t clen = f->code_len;
    uint32_t pc = 0;
    uint64_t res_buf[4] = {0, 0, 0, 0};
    int rc = -1;

    while (pc < clen) {
        uint32_t op_pc = pc;
        uint8_t op = code[pc++];
        uint64_t a, b, c;
        uint32_t u, u2;
        int64_t s64;
        uint32_t npc;
        int freturn;

        switch (op) {
        case 0x00: // unreachable
            goto trap;
        case 0x01: // nop
            break;
        case 0x02:
        case 0x03: { // block / loop
            uint32_t arity = 0;
            if (parse_blocktype(m, code, clen, &pc, &arity) != 0)
                goto trap;
            if (m->csp >= m->ccap)
                goto trap;
            uint32_t endp = f->match_end[op_pc];
            if (endp == WASM_INVALID)
                goto trap;
            wasm_ctrl_t *fr = &m->cstack[m->csp++];
            fr->kind = (op == 0x02) ? CTRL_BLOCK : CTRL_LOOP;
            fr->start_pc = pc;
            fr->end_pc = endp;
            fr->else_pc = WASM_INVALID;
            fr->stack_height = m->vsp;
            fr->result_arity = arity;
            break;
        }
        case 0x04: { // if
            if (wpop(m, &a) != 0)
                goto trap;
            uint32_t arity = 0;
            if (parse_blocktype(m, code, clen, &pc, &arity) != 0)
                goto trap;
            uint32_t endp = f->match_end[op_pc];
            uint32_t elsep = f->match_else[op_pc];
            if (endp == WASM_INVALID)
                goto trap;
            if ((uint32_t)a != 0) {
                if (m->csp >= m->ccap)
                    goto trap;
                wasm_ctrl_t *fr = &m->cstack[m->csp++];
                fr->kind = CTRL_IF;
                fr->start_pc = pc;
                fr->end_pc = endp;
                fr->else_pc = elsep;
                fr->stack_height = m->vsp;
                fr->result_arity = arity;
            } else if (elsep != WASM_INVALID) {
                if (m->csp >= m->ccap)
                    goto trap;
                wasm_ctrl_t *fr = &m->cstack[m->csp++];
                fr->kind = CTRL_IF;
                fr->start_pc = pc;
                fr->end_pc = endp;
                fr->else_pc = elsep;
                fr->stack_height = m->vsp;
                fr->result_arity = arity;
                pc = elsep + 1;
            } else {
                pc = endp + 1;
            }
            break;
        }
        case 0x05: { // else (reached while executing then-branch)
            uint32_t endp = f->match_end[op_pc];
            if (endp == WASM_INVALID || m->csp <= base_c)
                goto trap;
            m->csp--;
            pc = endp + 1;
            break;
        }
        case 0x0b: // end
            if (m->csp > base_c) {
                m->csp--;
            } else {
                goto func_return;
            }
            break;
        case 0x0c: // br
            if (c_u32(code, clen, &pc, &u) != 0)
                goto trap;
            if (do_branch(m, u, base_c, &npc, &freturn) != 0)
                goto trap;
            if (freturn)
                goto func_return;
            pc = npc;
            break;
        case 0x0d: // br_if
            if (c_u32(code, clen, &pc, &u) != 0)
                goto trap;
            if (wpop(m, &a) != 0)
                goto trap;
            if ((uint32_t)a != 0) {
                if (do_branch(m, u, base_c, &npc, &freturn) != 0)
                    goto trap;
                if (freturn)
                    goto func_return;
                pc = npc;
            }
            break;
        case 0x0e: { // br_table
            uint32_t n = 0;
            if (c_u32(code, clen, &pc, &n) != 0 || n > 64)
                goto trap;
            uint32_t labels[65];
            for (uint32_t i = 0; i <= n; i++)
                if (c_u32(code, clen, &pc, &labels[i]) != 0)
                    goto trap;
            if (wpop(m, &a) != 0)
                goto trap;
            uint32_t idx = (uint32_t)a;
            uint32_t depth = (idx < n) ? labels[idx] : labels[n];
            if (do_branch(m, depth, base_c, &npc, &freturn) != 0)
                goto trap;
            if (freturn)
                goto func_return;
            pc = npc;
            break;
        }
        case 0x0f: // return
            goto func_return;
        case 0x10: // call
            if (c_u32(code, clen, &pc, &u) != 0)
                goto trap;
            if (do_call(m, u, depth) != 0)
                goto trap;
            break;
        case 0x11: { // call_indirect
            if (c_u32(code, clen, &pc, &u) != 0)
                goto trap;
            if (c_u32(code, clen, &pc, &u2) != 0)
                goto trap;
            if (wpop(m, &a) != 0)
                goto trap;
            if ((uint32_t)a >= m->table_size || m->table == NULL)
                goto trap;
            uint32_t fidx2 = m->table[(uint32_t)a];
            if (fidx2 >= m->nfuncs || m->funcs[fidx2].type_idx != u)
                goto trap;
            if (do_call(m, fidx2, depth) != 0)
                goto trap;
            break;
        }
        case 0x1a: // drop
            if (wpop(m, &a) != 0)
                goto trap;
            break;
        case 0x1b: // select
            if (wpop(m, &c) != 0 || wpop(m, &b) != 0 || wpop(m, &a) != 0)
                goto trap;
            if (wpush(m, ((uint32_t)c != 0) ? a : b) != 0)
                goto trap;
            break;
        case 0x20: // local.get
            if (c_u32(code, clen, &pc, &u) != 0 || u >= nloc)
                goto trap;
            if (wpush(m, locals[u]) != 0)
                goto trap;
            break;
        case 0x21: // local.set
            if (c_u32(code, clen, &pc, &u) != 0 || u >= nloc)
                goto trap;
            if (wpop(m, &a) != 0)
                goto trap;
            locals[u] = a;
            break;
        case 0x22: // local.tee
            if (c_u32(code, clen, &pc, &u) != 0 || u >= nloc)
                goto trap;
            if (m->vsp == 0)
                goto trap;
            locals[u] = m->vstack[m->vsp - 1];
            break;
        case 0x23: // global.get
            if (c_u32(code, clen, &pc, &u) != 0 || u >= m->nglobals)
                goto trap;
            if (wpush(m, m->globals[u].val) != 0)
                goto trap;
            break;
        case 0x24: // global.set
            if (c_u32(code, clen, &pc, &u) != 0 || u >= m->nglobals)
                goto trap;
            if (wpop(m, &a) != 0)
                goto trap;
            m->globals[u].val = a;
            break;
        case 0x28: case 0x29: case 0x2a: case 0x2b: case 0x2c: case 0x2d:
        case 0x2e: case 0x2f: case 0x30: case 0x31: case 0x32: case 0x33:
        case 0x34: case 0x35: { // loads
            if (c_u32(code, clen, &pc, &u) != 0)
                goto trap;
            if (c_u32(code, clen, &pc, &u2) != 0)
                goto trap;
            if (wpop(m, &a) != 0)
                goto trap;
            uint32_t size = 4;
            bool sign = false;
            bool is64 = false;
            switch (op) {
            case 0x28: size = 4; break;
            case 0x29: size = 8; is64 = true; break;
            case 0x2a: size = 4; break;
            case 0x2b: size = 8; is64 = true; break;
            case 0x2c: size = 1; sign = true; break;
            case 0x2d: size = 1; break;
            case 0x2e: size = 2; sign = true; break;
            case 0x2f: size = 2; break;
            case 0x30: size = 1; sign = true; is64 = true; break;
            case 0x31: size = 1; is64 = true; break;
            case 0x32: size = 2; sign = true; is64 = true; break;
            case 0x33: size = 2; is64 = true; break;
            case 0x34: size = 4; sign = true; is64 = true; break;
            case 0x35: size = 4; is64 = true; break;
            }
            uint64_t ea = (uint64_t)(uint32_t)a + (uint64_t)u2;
            uint64_t mem_len = (uint64_t)m->mem_pages * WASM_PAGE;
            if (m->mem == NULL || ea > mem_len || size > mem_len - ea)
                goto trap;
            uint64_t v = 0;
            for (uint32_t i = 0; i < size; i++)
                v |= (uint64_t)m->mem[ea + i] << (8 * i);
            if (is64) {
                if (sign && size == 1) v = (uint64_t)(int64_t)(int8_t)v;
                else if (sign && size == 2) v = (uint64_t)(int64_t)(int16_t)v;
                else if (sign && size == 4) v = (uint64_t)(int64_t)(int32_t)v;
            } else {
                if (sign && size == 1) v = (uint32_t)(int32_t)(int8_t)v;
                else if (sign && size == 2) v = (uint32_t)(int32_t)(int16_t)v;
                else v = (uint32_t)v;
            }
            if (wpush(m, v) != 0)
                goto trap;
            break;
        }
        case 0x36: case 0x37: case 0x38: case 0x39: case 0x3a: case 0x3b:
        case 0x3c: case 0x3d: case 0x3e: { // stores
            if (c_u32(code, clen, &pc, &u) != 0)
                goto trap;
            if (c_u32(code, clen, &pc, &u2) != 0)
                goto trap;
            if (wpop(m, &a) != 0 || wpop(m, &b) != 0) // a=value, b=addr
                goto trap;
            uint32_t size = 4;
            switch (op) {
            case 0x36: size = 4; break;
            case 0x37: size = 8; break;
            case 0x38: size = 4; break;
            case 0x39: size = 8; break;
            case 0x3a: case 0x3c: size = 1; break;
            case 0x3b: case 0x3d: size = 2; break;
            case 0x3e: size = 4; break;
            }
            uint64_t ea = (uint64_t)(uint32_t)b + (uint64_t)u2;
            uint64_t mem_len = (uint64_t)m->mem_pages * WASM_PAGE;
            if (m->mem == NULL || ea > mem_len || size > mem_len - ea)
                goto trap;
            for (uint32_t i = 0; i < size; i++)
                m->mem[ea + i] = (uint8_t)(a >> (8 * i));
            break;
        }
        case 0x3f: // memory.size
            if (c_u32(code, clen, &pc, &u) != 0)
                goto trap;
            if (wpush(m, m->mem_pages) != 0)
                goto trap;
            break;
        case 0x40: { // memory.grow
            if (c_u32(code, clen, &pc, &u) != 0)
                goto trap;
            if (wpop(m, &a) != 0)
                goto trap;
            uint32_t delta = (uint32_t)a;
            uint32_t old = m->mem_pages;
            if (delta == 0) {
                if (wpush(m, old) != 0) goto trap;
                break;
            }
            if (delta > 65535 || old + delta > m->mem_max_pages || old + delta > 1024) {
                if (wpush(m, 0xFFFFFFFFu) != 0) goto trap;
                break;
            }
            uint8_t *nm = (uint8_t *)realloc(m->mem, (size_t)(old + delta) * WASM_PAGE);
            if (nm == NULL) {
                if (wpush(m, 0xFFFFFFFFu) != 0) goto trap;
                break;
            }
            memset(nm + (size_t)old * WASM_PAGE, 0, (size_t)delta * WASM_PAGE);
            m->mem = nm;
            m->mem_pages = old + delta;
            if (wpush(m, old) != 0) goto trap;
            break;
        }
        case 0x41: // i32.const
            if (c_sleb(code, clen, &pc, 32, &s64) != 0)
                goto trap;
            if (wpush(m, (uint32_t)(int32_t)s64) != 0)
                goto trap;
            break;
        case 0x42: // i64.const
            if (c_sleb(code, clen, &pc, 64, &s64) != 0)
                goto trap;
            if (wpush(m, (uint64_t)s64) != 0)
                goto trap;
            break;
        case 0x45: // i32.eqz
            if (wpop(m, &a) != 0) goto trap;
            if (wpush(m, (uint32_t)a == 0) != 0) goto trap;
            break;
        case 0x46: case 0x47: case 0x48: case 0x49: case 0x4a: case 0x4b:
        case 0x4c: case 0x4d: case 0x4e: case 0x4f: { // i32 comparisons
            if (wpop(m, &b) != 0 || wpop(m, &a) != 0) goto trap;
            uint32_t x = (uint32_t)a, y = (uint32_t)b;
            int r = 0;
            switch (op) {
            case 0x46: r = x == y; break;
            case 0x47: r = x != y; break;
            case 0x48: r = (int32_t)x < (int32_t)y; break;
            case 0x49: r = x < y; break;
            case 0x4a: r = (int32_t)x > (int32_t)y; break;
            case 0x4b: r = x > y; break;
            case 0x4c: r = (int32_t)x <= (int32_t)y; break;
            case 0x4d: r = x <= y; break;
            case 0x4e: r = (int32_t)x >= (int32_t)y; break;
            case 0x4f: r = x >= y; break;
            }
            if (wpush(m, (uint64_t)(uint32_t)r) != 0) goto trap;
            break;
        }
        case 0x50: // i64.eqz
            if (wpop(m, &a) != 0) goto trap;
            if (wpush(m, a == 0) != 0) goto trap;
            break;
        case 0x51: case 0x52: case 0x53: case 0x54: case 0x55: case 0x56:
        case 0x57: case 0x58: case 0x59: case 0x5a: { // i64 comparisons
            if (wpop(m, &b) != 0 || wpop(m, &a) != 0) goto trap;
            int r = 0;
            switch (op) {
            case 0x51: r = a == b; break;
            case 0x52: r = a != b; break;
            case 0x53: r = (int64_t)a < (int64_t)b; break;
            case 0x54: r = a < b; break;
            case 0x55: r = (int64_t)a > (int64_t)b; break;
            case 0x56: r = a > b; break;
            case 0x57: r = (int64_t)a <= (int64_t)b; break;
            case 0x58: r = a <= b; break;
            case 0x59: r = (int64_t)a >= (int64_t)b; break;
            case 0x5a: r = a >= b; break;
            }
            if (wpush(m, (uint64_t)(uint32_t)r) != 0) goto trap;
            break;
        }
        case 0x67: { // i32.clz
            if (wpop(m, &a) != 0) goto trap;
            uint32_t x = (uint32_t)a;
            if (wpush(m, x ? (uint32_t)__builtin_clz(x) : 32) != 0) goto trap;
            break;
        }
        case 0x68: { // i32.ctz
            if (wpop(m, &a) != 0) goto trap;
            uint32_t x = (uint32_t)a;
            if (wpush(m, x ? (uint32_t)__builtin_ctz(x) : 32) != 0) goto trap;
            break;
        }
        case 0x69: { // i32.popcnt
            if (wpop(m, &a) != 0) goto trap;
            if (wpush(m, (uint32_t)__builtin_popcount((uint32_t)a)) != 0) goto trap;
            break;
        }
        case 0x6a: case 0x6b: case 0x6c: case 0x6d: case 0x6e: case 0x6f:
        case 0x70: case 0x71: case 0x72: case 0x73: case 0x74: case 0x75:
        case 0x76: case 0x77: case 0x78: { // i32 arithmetic
            if (wpop(m, &b) != 0 || wpop(m, &a) != 0) goto trap;
            uint32_t x = (uint32_t)a, y = (uint32_t)b;
            uint32_t r = 0;
            switch (op) {
            case 0x6a: r = x + y; break;
            case 0x6b: r = x - y; break;
            case 0x6c: r = x * y; break;
            case 0x6d: {
                int64_t sx = (int32_t)x, sy = (int32_t)y;
                if (sy == 0 || (sx == (-2147483647 - 1) && sy == -1)) goto trap;
                r = (uint32_t)(int32_t)(sx / sy);
                break;
            }
            case 0x6e:
                if (y == 0) goto trap;
                r = x / y;
                break;
            case 0x6f: {
                int64_t sx = (int32_t)x, sy = (int32_t)y;
                if (sy == 0) goto trap;
                if (sx == (-2147483647 - 1) && sy == -1) r = 0;
                else r = (uint32_t)(int32_t)(sx % sy);
                break;
            }
            case 0x70:
                if (y == 0) goto trap;
                r = x % y;
                break;
            case 0x71: r = x & y; break;
            case 0x72: r = x | y; break;
            case 0x73: r = x ^ y; break;
            case 0x74: r = x << (y & 31); break;
            case 0x75: r = (uint32_t)((int32_t)x >> (y & 31)); break;
            case 0x76: r = x >> (y & 31); break;
            case 0x77: r = (uint32_t)rotl32(x, y); break;
            case 0x78: r = (uint32_t)rotr32(x, y); break;
            }
            if (wpush(m, r) != 0) goto trap;
            break;
        }
        case 0x79: { // i64.clz
            if (wpop(m, &a) != 0) goto trap;
            if (wpush(m, a ? (uint64_t)__builtin_clzll(a) : 64) != 0) goto trap;
            break;
        }
        case 0x7a: { // i64.ctz
            if (wpop(m, &a) != 0) goto trap;
            if (wpush(m, a ? (uint64_t)__builtin_ctzll(a) : 64) != 0) goto trap;
            break;
        }
        case 0x7b: // i64.popcnt
            if (wpop(m, &a) != 0) goto trap;
            if (wpush(m, (uint64_t)__builtin_popcountll(a)) != 0) goto trap;
            break;
        case 0x7c: case 0x7d: case 0x7e: case 0x7f: case 0x80: case 0x81:
        case 0x82: case 0x83: case 0x84: case 0x85: case 0x86: case 0x87:
        case 0x88: case 0x89: case 0x8a: { // i64 arithmetic
            if (wpop(m, &b) != 0 || wpop(m, &a) != 0) goto trap;
            uint64_t r = 0;
            switch (op) {
            case 0x7c: r = a + b; break;
            case 0x7d: r = a - b; break;
            case 0x7e: r = a * b; break;
            case 0x7f: {
                if (b == 0 || ((int64_t)a == ((int64_t)-9223372036854775807LL - 1) && (int64_t)b == -1)) goto trap;
                r = (uint64_t)((int64_t)a / (int64_t)b);
                break;
            }
            case 0x80:
                if (b == 0) goto trap;
                r = a / b;
                break;
            case 0x81: {
                if (b == 0) goto trap;
                if ((int64_t)a == ((int64_t)-9223372036854775807LL - 1) && (int64_t)b == -1) r = 0;
                else r = (uint64_t)((int64_t)a % (int64_t)b);
                break;
            }
            case 0x82:
                if (b == 0) goto trap;
                r = a % b;
                break;
            case 0x83: r = a & b; break;
            case 0x84: r = a | b; break;
            case 0x85: r = a ^ b; break;
            case 0x86: r = a << (b & 63); break;
            case 0x87: r = (uint64_t)((int64_t)a >> (b & 63)); break;
            case 0x88: r = a >> (b & 63); break;
            case 0x89: r = rotl64(a, (uint32_t)b); break;
            case 0x8a: r = rotr64(a, (uint32_t)b); break;
            }
            if (wpush(m, r) != 0) goto trap;
            break;
        }
        case 0xa7: // i32.wrap_i64
            if (wpop(m, &a) != 0) goto trap;
            if (wpush(m, (uint32_t)a) != 0) goto trap;
            break;
        case 0xac: // i64.extend_i32_s
            if (wpop(m, &a) != 0) goto trap;
            if (wpush(m, (uint64_t)(int64_t)(int32_t)(uint32_t)a) != 0) goto trap;
            break;
        case 0xad: // i64.extend_i32_u
            if (wpop(m, &a) != 0) goto trap;
            if (wpush(m, (uint32_t)a) != 0) goto trap;
            break;
        case 0xc0: // i32.extend8_s
            if (wpop(m, &a) != 0) goto trap;
            if (wpush(m, (uint32_t)(int32_t)(int8_t)(uint32_t)a) != 0) goto trap;
            break;
        case 0xc1: // i32.extend16_s
            if (wpop(m, &a) != 0) goto trap;
            if (wpush(m, (uint32_t)(int32_t)(int16_t)(uint32_t)a) != 0) goto trap;
            break;
        case 0xc2: // i64.extend8_s
            if (wpop(m, &a) != 0) goto trap;
            if (wpush(m, (uint64_t)(int64_t)(int8_t)a) != 0) goto trap;
            break;
        case 0xc3: // i64.extend16_s
            if (wpop(m, &a) != 0) goto trap;
            if (wpush(m, (uint64_t)(int64_t)(int16_t)a) != 0) goto trap;
            break;
        case 0xc4: // i64.extend32_s
            if (wpop(m, &a) != 0) goto trap;
            if (wpush(m, (uint64_t)(int64_t)(int32_t)a) != 0) goto trap;
            break;
        default:
            goto trap;
        }
        continue;

    func_return:
        {
            uint32_t nres = ty->nresults;
            if (m->vsp - base_v < nres)
                goto trap;
            for (uint32_t i = 0; i < nres; i++)
                res_buf[i] = m->vstack[m->vsp - nres + i];
            rc = 0;
        }
        goto done;
    }

    rc = 0;
    goto done;

trap:
    rc = -1;

done:
    m->vsp = base_v;
    m->lsp = base_l;
    m->csp = base_c;
    if (rc == 0 && res != NULL) {
        for (uint32_t i = 0; i < ty->nresults; i++)
            res[i] = res_buf[i];
    }
    return rc;
}

static int do_call(wasm_module_t *m, uint32_t fidx, int depth)
{
    if (fidx >= m->nfuncs)
        return -1;
    wasm_type_t *ty = &m->types[m->funcs[fidx].type_idx];
    uint32_t nargs = ty->nparams;
    if (nargs > 16 || m->vsp < nargs)
        return -1;
    uint64_t args[16];
    for (int i = (int)nargs - 1; i >= 0; i--)
        args[i] = m->vstack[--m->vsp];
    uint64_t res[4] = {0, 0, 0, 0};
    int rc = exec_func(m, fidx, args, (int)nargs, res, depth + 1);
    if (rc != 0)
        return rc;
    for (uint32_t i = 0; i < ty->nresults; i++)
        if (wpush(m, res[i]) != 0)
            return -1;
    return 0;
}

static int wasm_call_index(wasm_module_t *m, uint32_t fidx,
                           const uint64_t *args, int nargs, uint64_t *result)
{
    if (m == NULL || fidx >= m->nfuncs)
        return -1;
    wasm_type_t *ty = &m->types[m->funcs[fidx].type_idx];
    if ((uint32_t)nargs != ty->nparams)
        return -1;
    uint64_t a[16];
    for (uint32_t i = 0; i < ty->nparams; i++)
        a[i] = (args != NULL) ? args[i] : 0;
    uint64_t res[4] = {0, 0, 0, 0};
    int rc = exec_func(m, fidx, a, nargs, res, 0);
    if (rc == 0 && result != NULL)
        *result = (ty->nresults > 0) ? res[0] : 0;
    return rc;
}

int wasm_call(wasm_module_t *m, const char *export_name,
              const uint64_t *args, int nargs, uint64_t *result)
{
    if (m == NULL || export_name == NULL)
        return -1;
    for (uint32_t i = 0; i < m->nexports; i++) {
        if (m->exports[i].kind == 0 &&
            strcmp(m->exports[i].name, export_name) == 0) {
            return wasm_call_index(m, m->exports[i].index, args, nargs, result);
        }
    }
    return -1;
}

int wasm_memory(wasm_module_t *m, uint8_t **data, size_t *len)
{
    if (m == NULL || data == NULL || len == NULL)
        return -1;
    *data = m->mem;
    *len = (size_t)m->mem_pages * WASM_PAGE;
    return 0;
}

void wasm_free(wasm_module_t *m)
{
    if (m == NULL)
        return;
    for (uint32_t i = 0; i < m->nfuncs; i++) {
        free(m->funcs[i].local_types);
        free(m->funcs[i].match_end);
        free(m->funcs[i].match_else);
    }
    free(m->funcs);
    if (m->imports != NULL) {
        for (uint32_t i = 0; i < m->nimports; i++) {
            free(m->imports[i].module);
            free(m->imports[i].name);
        }
        free(m->imports);
    }
    free(m->types);
    free(m->table);
    free(m->mem);
    free(m->globals);
    if (m->exports != NULL) {
        for (uint32_t i = 0; i < m->nexports; i++)
            free(m->exports[i].name);
        free(m->exports);
    }
    free(m->vstack);
    free(m->lstack);
    free(m->cstack);
    free(m->bytes);
    free(m);
}
