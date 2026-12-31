// Copyright (c) 2026 Himanshu Goel
// MIT License
//
// Tiny focused assembler for the kernel boot/trampoline stubs. See
// tinycc_mini_asm.h.

#include "tinycc_mini_asm.h"

#define MAS_MAX_SECTIONS 8
#define MAS_MAX_SYMBOLS 128
#define MAS_MAX_RELOCS 32
#define MAS_LINE 1024

typedef struct {
    char name[32];
    uint8_t *buf;
    size_t len;
    size_t cap;
    uint64_t base;
    int target;   // 0 boot blob, 1 tramp blob
    int output;   // included in output blob
    int nobits;
} mas_sec_t;

typedef struct {
    char name[64];
    int sec;
    uint64_t off;
    uint64_t val;
    int defined;
    int is_const;
} mas_sym_t;

typedef struct {
    int cls; // 0 gp, 1 control, 2 segment
    int num;
    int size;
} mas_reg_t;

typedef enum {
    OP_NONE,
    OP_REG,
    OP_IMM,
    OP_MEM,
    OP_BARE,
} op_kind_t;

typedef struct {
    op_kind_t kind;
    mas_reg_t reg;
    char expr[256];
    int has_base;
    mas_reg_t base;
} mas_op_t;

typedef struct {
    mas_sec_t sec[MAS_MAX_SECTIONS];
    int nsec;
    mas_sym_t sym[MAS_MAX_SYMBOLS];
    int nsym;
    int mode; // 16/32/64
    int cur_sec;
    int pass;
    int final;
    int err;
    int err_line;
    char errmsg[128];
    tinycc_asm_reloc_t rel[MAS_MAX_RELOCS];
    int nrel;
    int line_no;
    char macros[16][32];
    int nmacros;
    int cond_parent[16];
    int cond_active[16];
    int cond_taken[16];
    int cond_sp;
} mas_t;

typedef struct {
    uint64_t val;
    int unresolved;
    char uname[64];
} mas_val_t;

static void mas_err(mas_t *a, const char *msg)
{
    if (a->err)
        return;
    a->err = 1;
    a->err_line = a->line_no;
    int i = 0;
    while (msg != NULL && msg[i] != 0 && i < 127) {
        a->errmsg[i] = msg[i];
        i++;
    }
    a->errmsg[i] = 0;
}

static int mas_streq(const char *a, const char *b)
{
    return strcmp(a, b) == 0;
}

static int mas_is_space(char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

static void mas_trim(char *s)
{
    int n = (int)strlen(s);
    int start = 0;
    while (start < n && mas_is_space(s[start]))
        start++;
    int end = n;
    while (end > start && mas_is_space(s[end - 1]))
        end--;
    if (start > 0) {
        for (int i = 0; i < end - start; i++)
            s[i] = s[start + i];
    }
    s[end - start] = 0;
}

static uint64_t mas_align_up(uint64_t v, uint64_t a)
{
    if (a == 0)
        return v;
    return (v + a - 1) & ~(a - 1);
}

static int mas_sec_find(mas_t *a, const char *name)
{
    for (int i = 0; i < a->nsec; i++)
        if (mas_streq(a->sec[i].name, name))
            return i;
    return -1;
}

static int mas_sec_add(mas_t *a, const char *name, uint64_t base,
                       int target, int output, int nobits)
{
    if (a->nsec >= MAS_MAX_SECTIONS)
        return -1;
    mas_sec_t *s = &a->sec[a->nsec];
    memset(s, 0, sizeof(*s));
    int i = 0;
    while (name[i] != 0 && i < 31) {
        s->name[i] = name[i];
        i++;
    }
    s->name[i] = 0;
    s->base = base;
    s->target = target;
    s->output = output;
    s->nobits = nobits;
    return a->nsec++;
}

static int mas_sec_reserve(mas_t *a, mas_sec_t *s, size_t extra)
{
    if (s->len + extra <= s->cap)
        return 0;
    size_t ncap = s->cap ? s->cap * 2 : 256;
    while (ncap < s->len + extra)
        ncap *= 2;
    uint8_t *nb = (uint8_t *)realloc(s->buf, ncap);
    if (nb == NULL) {
        mas_err(a, "out of memory");
        return -1;
    }
    s->buf = nb;
    s->cap = ncap;
    return 0;
}

static int mas_put8(mas_t *a, uint8_t v)
{
    mas_sec_t *s = &a->sec[a->cur_sec];
    if (mas_sec_reserve(a, s, 1) != 0)
        return -1;
    s->buf[s->len++] = v;
    return 0;
}

static int mas_putn(mas_t *a, const uint8_t *p, size_t n)
{
    mas_sec_t *s = &a->sec[a->cur_sec];
    if (mas_sec_reserve(a, s, n) != 0)
        return -1;
    for (size_t i = 0; i < n; i++)
        s->buf[s->len++] = p[i];
    return 0;
}

static int mas_put_le16(mas_t *a, uint16_t v)
{
    if (mas_put8(a, (uint8_t)v) != 0) return -1;
    return mas_put8(a, (uint8_t)(v >> 8));
}

static int mas_put_le32(mas_t *a, uint32_t v)
{
    for (int i = 0; i < 4; i++)
        if (mas_put8(a, (uint8_t)(v >> (8 * i))) != 0)
            return -1;
    return 0;
}

static int mas_put_le64(mas_t *a, uint64_t v)
{
    for (int i = 0; i < 8; i++)
        if (mas_put8(a, (uint8_t)(v >> (8 * i))) != 0)
            return -1;
    return 0;
}

static void mas_add_reloc(mas_t *a, const char *name, size_t sec_off)
{
    if (a->nrel >= MAS_MAX_RELOCS) {
        mas_err(a, "too many relocations");
        return;
    }
    mas_sec_t *s = &a->sec[a->cur_sec];
    tinycc_asm_reloc_t *r = &a->rel[a->nrel++];
    memset(r, 0, sizeof(*r));
    int i = 0;
    while (name[i] != 0 && i < 63) {
        r->name[i] = name[i];
        i++;
    }
    r->name[i] = 0;
    r->target = s->target;
    if (s->target == 0)
        r->offset = sec_off;
    else
        r->offset = (size_t)(s->base - 0xf000ULL) + sec_off;
}

static mas_sym_t *mas_sym_find(mas_t *a, const char *name)
{
    for (int i = 0; i < a->nsym; i++)
        if (mas_streq(a->sym[i].name, name))
            return &a->sym[i];
    return NULL;
}

static mas_sym_t *mas_sym_set(mas_t *a, const char *name, int sec,
                              uint64_t off, uint64_t val, int is_const)
{
    mas_sym_t *s = mas_sym_find(a, name);
    if (s == NULL) {
        if (a->nsym >= MAS_MAX_SYMBOLS) {
            mas_err(a, "too many symbols");
            return NULL;
        }
        s = &a->sym[a->nsym++];
        memset(s, 0, sizeof(*s));
        int i = 0;
        while (name[i] != 0 && i < 63) {
            s->name[i] = name[i];
            i++;
        }
        s->name[i] = 0;
    }
    s->sec = sec;
    s->off = off;
    s->val = val;
    s->defined = 1;
    s->is_const = is_const;
    return s;
}

static int mas_is_ident_start(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           c == '_' || c == '.';
}

static int mas_is_ident_char(char c)
{
    return mas_is_ident_start(c) || (c >= '0' && c <= '9');
}

typedef struct {
    mas_t *a;
    const char *p;
} ex_t;

static void ex_ws(ex_t *e)
{
    while (*e->p == ' ' || *e->p == '\t')
        e->p++;
}

static uint64_t ex_primary(ex_t *e, mas_val_t *out);

static uint64_t ex_unary(ex_t *e, mas_val_t *out)
{
    ex_ws(e);
    if (*e->p == '+') { e->p++; return ex_unary(e, out); }
    if (*e->p == '-') { e->p++; return (uint64_t)(-(int64_t)ex_unary(e, out)); }
    if (*e->p == '~') { e->p++; return ~ex_unary(e, out); }
    return ex_primary(e, out);
}

static uint64_t ex_mul(ex_t *e, mas_val_t *out)
{
    uint64_t v = ex_unary(e, out);
    for (;;) {
        ex_ws(e);
        if (*e->p == '*') { e->p++; v *= ex_unary(e, out); }
        else if (*e->p == '/') {
            e->p++;
            uint64_t r = ex_unary(e, out);
            if (r == 0) { mas_err(e->a, "division by zero"); return 0; }
            v /= r;
        } else break;
    }
    return v;
}

static uint64_t ex_add(ex_t *e, mas_val_t *out)
{
    uint64_t v = ex_mul(e, out);
    for (;;) {
        ex_ws(e);
        if (*e->p == '+') { e->p++; v += ex_mul(e, out); }
        else if (*e->p == '-') { e->p++; v -= ex_mul(e, out); }
        else break;
    }
    return v;
}

static uint64_t ex_shift(ex_t *e, mas_val_t *out)
{
    uint64_t v = ex_add(e, out);
    for (;;) {
        ex_ws(e);
        if (e->p[0] == '<' && e->p[1] == '<') {
            e->p += 2;
            v <<= (ex_add(e, out) & 63);
        } else if (e->p[0] == '>' && e->p[1] == '>') {
            e->p += 2;
            v >>= (ex_add(e, out) & 63);
        } else break;
    }
    return v;
}

static uint64_t ex_and(ex_t *e, mas_val_t *out)
{
    uint64_t v = ex_shift(e, out);
    for (;;) {
        ex_ws(e);
        if (*e->p == '&') { e->p++; v &= ex_shift(e, out); }
        else break;
    }
    return v;
}

static uint64_t ex_xor(ex_t *e, mas_val_t *out)
{
    uint64_t v = ex_and(e, out);
    for (;;) {
        ex_ws(e);
        if (*e->p == '^') { e->p++; v ^= ex_and(e, out); }
        else break;
    }
    return v;
}

static uint64_t ex_or(ex_t *e, mas_val_t *out)
{
    uint64_t v = ex_xor(e, out);
    for (;;) {
        ex_ws(e);
        if (*e->p == '|') { e->p++; v |= ex_xor(e, out); }
        else break;
    }
    return v;
}

static uint64_t ex_primary(ex_t *e, mas_val_t *out)
{
    ex_ws(e);
    if (*e->p == '(') {
        e->p++;
        uint64_t v = ex_or(e, out);
        ex_ws(e);
        if (*e->p == ')') e->p++;
        else mas_err(e->a, "missing ')' in expression");
        return v;
    }
    if (*e->p >= '0' && *e->p <= '9') {
        uint64_t v = 0;
        if (e->p[0] == '0' && (e->p[1] == 'x' || e->p[1] == 'X')) {
            e->p += 2;
            int digits = 0;
            while (1) {
                char c = *e->p;
                int d = -1;
                if (c >= '0' && c <= '9') d = c - '0';
                else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
                else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
                if (d < 0) break;
                v = v * 16 + (uint64_t)d;
                e->p++;
                digits++;
            }
            if (digits == 0) mas_err(e->a, "bad hex literal");
            return v;
        }
        if (e->p[0] == '0' && (e->p[1] == 'b' || e->p[1] == 'B')) {
            e->p += 2;
            int digits = 0;
            while (*e->p == '0' || *e->p == '1') {
                v = v * 2 + (uint64_t)(*e->p - '0');
                e->p++;
                digits++;
            }
            if (digits == 0) mas_err(e->a, "bad binary literal");
            return v;
        }
        while (*e->p >= '0' && *e->p <= '9') {
            v = v * 10 + (uint64_t)(*e->p - '0');
            e->p++;
        }
        return v;
    }
    if (mas_is_ident_start(*e->p)) {
        char name[64];
        int n = 0;
        while (mas_is_ident_char(*e->p) && n < 63)
            name[n++] = *e->p++;
        name[n] = 0;
        mas_sym_t *s = mas_sym_find(e->a, name);
        if (s != NULL && s->defined)
            return s->val;
        out->unresolved = 1;
        if (out->uname[0] == 0) {
            for (int i = 0; i <= n && i < 63; i++)
                out->uname[i] = name[i];
        }
        return 0;
    }
    mas_err(e->a, "bad expression");
    return 0;
}

static mas_val_t mas_eval(mas_t *a, const char *s)
{
    mas_val_t v;
    memset(&v, 0, sizeof(v));
    ex_t e;
    e.a = a;
    e.p = s;
    v.val = ex_or(&e, &v);
    ex_ws(&e);
    if (*e.p != 0 && !a->err)
        mas_err(a, "trailing characters in expression");
    return v;
}

static int mas_fits_i8(uint64_t v)
{
    int64_t s = (int64_t)v;
    return s >= -128 && s <= 127;
}

static int mas_fits_i32(uint64_t v)
{
    int64_t s = (int64_t)v;
    return s >= -2147483648LL && s <= 2147483647LL;
}

static int mas_parse_reg(const char *s, mas_reg_t *r)
{
    while (*s == ' ')
        s++;
    if (*s != '%')
        return -1;
    s++;
    char name[16];
    int n = 0;
    while (*s != 0 && *s != ' ' && *s != ',' && n < 15)
        name[n++] = *s++;
    name[n] = 0;
    static const char *const gp64[8] = {"rax","rcx","rdx","rbx","rsp","rbp","rsi","rdi"};
    static const char *const gp32[8] = {"eax","ecx","edx","ebx","esp","ebp","esi","edi"};
    static const char *const gp16[8] = {"ax","cx","dx","bx","sp","bp","si","di"};
    static const char *const gp8[8] = {"al","cl","dl","bl","ah","ch","dh","bh"};
    for (int i = 0; i < 8; i++) {
        if (mas_streq(name, gp64[i])) { r->cls = 0; r->num = i; r->size = 64; return 0; }
        if (mas_streq(name, gp32[i])) { r->cls = 0; r->num = i; r->size = 32; return 0; }
        if (mas_streq(name, gp16[i])) { r->cls = 0; r->num = i; r->size = 16; return 0; }
        if (mas_streq(name, gp8[i]))  { r->cls = 0; r->num = i; r->size = 8;  return 0; }
    }
    if (name[0] == 'c' && name[1] == 'r' && name[2] >= '0' && name[2] <= '7' && name[3] == 0) {
        r->cls = 1; r->num = name[2] - '0'; r->size = 32; return 0;
    }
    static const char *const seg[6] = {"es","cs","ss","ds","fs","gs"};
    for (int i = 0; i < 6; i++)
        if (mas_streq(name, seg[i])) { r->cls = 2; r->num = i; r->size = 16; return 0; }
    return -1;
}

static int mas_split_ops(const char *s, char ops[][256], int max)
{
    int n = 0;
    const char *p = s;
    while (*p != 0 && n < max) {
        while (*p == ' ' || *p == '\t')
            p++;
        if (*p == 0)
            break;
        char *d = ops[n];
        int di = 0;
        int depth = 0;
        while (*p != 0) {
            if (*p == '(')
                depth++;
            else if (*p == ')' && depth > 0)
                depth--;
            if (*p == ',' && depth == 0)
                break;
            if (di < 255)
                d[di++] = *p;
            p++;
        }
        d[di] = 0;
        mas_trim(d);
        n++;
        if (*p == ',')
            p++;
    }
    return n;
}

static int mas_parse_op(mas_t *a, const char *s, mas_op_t *op)
{
    memset(op, 0, sizeof(*op));
    mas_trim((char *)s);
    if (s[0] == 0)
        return -1;
    if (s[0] == '%') {
        if (mas_parse_reg(s, &op->reg) != 0) {
            mas_err(a, "bad register");
            return -1;
        }
        op->kind = OP_REG;
        return 0;
    }
    if (s[0] == '$') {
        op->kind = OP_IMM;
        int i = 0;
        s++;
        while (*s != 0 && i < 255)
            op->expr[i++] = *s++;
        op->expr[i] = 0;
        mas_trim(op->expr);
        return 0;
    }
    const char *lp = NULL;
    int depth = 0;
    for (const char *p = s; *p != 0; p++) {
        if (*p == '(' && depth == 0) { lp = p; break; }
    }
    if (lp != NULL) {
        op->kind = OP_MEM;
        const char *rp = NULL;
        depth = 0;
        for (const char *p = lp; *p != 0; p++) {
            if (*p == '(') depth++;
            else if (*p == ')') { depth--; if (depth == 0) { rp = p; break; } }
        }
        if (rp == NULL) {
            mas_err(a, "unterminated memory operand");
            return -1;
        }
        if (lp == s) {
            int i = 0;
            for (const char *p = lp + 1; p < rp && i < 255; p++)
                op->expr[i++] = *p;
            op->expr[i] = 0;
            mas_trim(op->expr);
            if (op->expr[0] == '%') {
                if (mas_parse_reg(op->expr, &op->base) != 0) {
                    mas_err(a, "bad base register");
                    return -1;
                }
                op->has_base = 1;
                op->expr[0] = 0;
            } else {
                op->has_base = 0;
            }
        } else {
            int i = 0;
            for (const char *p = s; p < lp && i < 255; p++)
                op->expr[i++] = *p;
            op->expr[i] = 0;
            mas_trim(op->expr);
            char rb[32];
            int ri = 0;
            for (const char *p = lp + 1; p < rp && ri < 31; p++)
                rb[ri++] = *p;
            rb[ri] = 0;
            mas_trim(rb);
            if (rb[0] != '%' || mas_parse_reg(rb, &op->base) != 0) {
                mas_err(a, "bad base register");
                return -1;
            }
            op->has_base = 1;
        }
        return 0;
    }
    op->kind = OP_BARE;
    int i = 0;
    while (*s != 0 && i < 255)
        op->expr[i++] = *s++;
    op->expr[i] = 0;
    mas_trim(op->expr);
    return 0;
}

static void mas_emit_op_prefix(mas_t *a, int size)
{
    if (size == 64)
        mas_put8(a, 0x48);
    else if ((a->mode == 16 && size == 32) || (a->mode != 16 && size == 16))
        mas_put8(a, 0x66);
}

static void mas_emit_imm(mas_t *a, uint64_t v, int unres, const char *uname,
                         int size, size_t slot_off, int record_reloc)
{
    if (a->final && unres) {
        if (record_reloc)
            mas_add_reloc(a, uname, slot_off);
        else
            mas_err(a, "unresolved value");
        v = 0;
    }
    if (size == 1)
        mas_put8(a, (uint8_t)v);
    else if (size == 2)
        mas_put_le16(a, (uint16_t)v);
    else if (size == 4)
        mas_put_le32(a, (uint32_t)v);
    else
        mas_put_le64(a, v);
}

// Emit a ModRM memory operand (absolute or disp(base)).
static int mas_emit_mem(mas_t *a, const mas_op_t *op, int reg_field,
                        int record_reloc)
{
    mas_val_t v;
    memset(&v, 0, sizeof(v));
    if (op->has_base) {
        if (op->expr[0] == 0) {
            v.val = 0;
        } else {
            v = mas_eval(a, op->expr);
            if (a->err) return -1;
        }
        int base = op->base.num & 7;
        int need_sib = (base == 4);
        int mod;
        int disp_size = 0;
        if (v.unresolved && !a->final) {
            mod = 2; disp_size = 4;
        } else if (v.val == 0 && base != 5) {
            mod = 0;
        } else if (mas_fits_i8(v.val) && !v.unresolved) {
            mod = 1; disp_size = 1;
        } else {
            mod = 2; disp_size = 4;
        }
        if (base == 5 && mod == 0) {
            mod = 1; disp_size = 1;
        }
        mas_put8(a, (uint8_t)((mod << 6) | ((reg_field & 7) << 3) | base));
        if (need_sib)
            mas_put8(a, 0x24);
        if (disp_size == 1) {
            size_t off = a->sec[a->cur_sec].len;
            mas_emit_imm(a, v.val, v.unresolved, v.uname, 1, off, 0);
        } else if (disp_size == 4) {
            size_t off = a->sec[a->cur_sec].len;
            mas_emit_imm(a, v.val, v.unresolved, v.uname, 4, off, record_reloc);
        }
        return 0;
    }

    v = mas_eval(a, op->expr);
    if (a->err) return -1;
    if (a->mode == 16) {
        mas_put8(a, (uint8_t)(((reg_field & 7) << 3) | 6));
        size_t off = a->sec[a->cur_sec].len;
        mas_emit_imm(a, v.val, v.unresolved, v.uname, 2, off, record_reloc);
    } else if (a->mode == 32) {
        mas_put8(a, (uint8_t)(((reg_field & 7) << 3) | 5));
        size_t off = a->sec[a->cur_sec].len;
        mas_emit_imm(a, v.val, v.unresolved, v.uname, 4, off, record_reloc);
    } else {
        // 64-bit absolute: SIB form with no base/index and disp32.
        mas_put8(a, (uint8_t)(((reg_field & 7) << 3) | 4));
        mas_put8(a, 0x25);
        size_t off = a->sec[a->cur_sec].len;
        mas_emit_imm(a, v.val, v.unresolved, v.uname, 4, off, record_reloc);
    }
    return 0;
}

static int mas_emit_mov(mas_t *a, mas_op_t *ops, int nops, int force_size)
{
    if (nops != 2) { mas_err(a, "mov needs 2 operands"); return -1; }
    mas_op_t *d = &ops[1], *s = &ops[0];
    if (s->kind == OP_REG && d->kind == OP_REG) {
        if (s->reg.cls == 0 && d->reg.cls == 0) {
            mas_emit_op_prefix(a, s->reg.size);
            mas_put8(a, 0x89);
            mas_put8(a, (uint8_t)(0xC0 | ((s->reg.num & 7) << 3) | (d->reg.num & 7)));
            return 0;
        }
        if (s->reg.cls == 1 && d->reg.cls == 0) { // mov %crN, %gp
            mas_put8(a, 0x0F); mas_put8(a, 0x20);
            mas_put8(a, (uint8_t)(0xC0 | ((s->reg.num & 7) << 3) | (d->reg.num & 7)));
            return 0;
        }
        if (s->reg.cls == 0 && d->reg.cls == 1) { // mov %gp, %crN
            mas_put8(a, 0x0F); mas_put8(a, 0x22);
            mas_put8(a, (uint8_t)(0xC0 | ((d->reg.num & 7) << 3) | (s->reg.num & 7)));
            return 0;
        }
        if (s->reg.cls == 0 && d->reg.cls == 2) { // mov %ax, %ds
            mas_put8(a, 0x8E);
            mas_put8(a, (uint8_t)(0xC0 | ((d->reg.num & 7) << 3) | (s->reg.num & 7)));
            return 0;
        }
        mas_err(a, "unsupported mov register form");
        return -1;
    }
    if (s->kind == OP_IMM && d->kind == OP_REG && d->reg.cls == 0) {
        mas_val_t v = mas_eval(a, s->expr);
        if (a->err) return -1;
        int size = d->reg.size;
        if (size == 64) {
            int fits = v.unresolved || mas_fits_i32(v.val);
            if (fits) {
                mas_put8(a, 0x48);
                mas_put8(a, 0xC7);
                mas_put8(a, (uint8_t)(0xC0 | (d->reg.num & 7)));
                size_t off = a->sec[a->cur_sec].len;
                mas_emit_imm(a, v.val, v.unresolved, v.uname, 4, off, 1);
            } else {
                mas_put8(a, 0x48);
                mas_put8(a, (uint8_t)(0xB8 + (d->reg.num & 7)));
                size_t off = a->sec[a->cur_sec].len;
                mas_emit_imm(a, v.val, v.unresolved, v.uname, 8, off, 0);
            }
        } else if (size == 8) {
            mas_put8(a, (uint8_t)(0xB0 + (d->reg.num & 7)));
            size_t off = a->sec[a->cur_sec].len;
            mas_emit_imm(a, v.val, v.unresolved, v.uname, 1, off, 1);
        } else {
            mas_emit_op_prefix(a, size);
            mas_put8(a, (uint8_t)(0xB8 + (d->reg.num & 7)));
            size_t off = a->sec[a->cur_sec].len;
            mas_emit_imm(a, v.val, v.unresolved, v.uname, size / 8, off, 1);
        }
        return 0;
    }
    if (s->kind == OP_IMM && (d->kind == OP_MEM || d->kind == OP_BARE)) {
        mas_val_t v = mas_eval(a, s->expr);
        if (a->err) return -1;
        int size = force_size ? force_size : 32;
        if (size == 8 && !v.unresolved && !mas_fits_i32(v.val)) {
            mas_err(a, "movq immediate to memory requires imm32");
            return -1;
        }
        int imm_size = size == 8 ? 4 : size / 8;
        mas_emit_op_prefix(a, size);
        mas_put8(a, 0xC7);
        if (mas_emit_mem(a, d, 0, 1) != 0)
            return -1;
        size_t off = a->sec[a->cur_sec].len;
        mas_emit_imm(a, v.val, v.unresolved, v.uname, imm_size, off, 1);
        return 0;
    }
    if (s->kind == OP_REG && s->reg.cls == 0 &&
        (d->kind == OP_MEM || d->kind == OP_BARE)) {
        if (a->mode == 32 && s->reg.size == 32 && s->reg.num == 0 &&
            !d->has_base) {
            mas_put8(a, 0xA3);
            mas_val_t v = mas_eval(a, d->expr);
            if (a->err) return -1;
            size_t off = a->sec[a->cur_sec].len;
            mas_emit_imm(a, v.val, v.unresolved, v.uname, 4, off, 1);
            return 0;
        }
        mas_emit_op_prefix(a, s->reg.size);
        mas_put8(a, s->reg.size == 8 ? 0x88 : 0x89);
        return mas_emit_mem(a, d, s->reg.num, 1);
    }
    if ((s->kind == OP_MEM || s->kind == OP_BARE) && d->kind == OP_REG &&
        d->reg.cls == 0) {
        if (a->mode == 32 && d->reg.size == 32 && d->reg.num == 0 &&
            !s->has_base) {
            mas_put8(a, 0xA1);
            mas_val_t v = mas_eval(a, s->expr);
            if (a->err) return -1;
            size_t off = a->sec[a->cur_sec].len;
            mas_emit_imm(a, v.val, v.unresolved, v.uname, 4, off, 1);
            return 0;
        }
        mas_emit_op_prefix(a, d->reg.size);
        mas_put8(a, d->reg.size == 8 ? 0x8A : 0x8B);
        return mas_emit_mem(a, s, d->reg.num, 1);
    }
    mas_err(a, "unsupported mov form");
    return -1;
}

static int mas_emit_alu_imm(mas_t *a, mas_op_t *ops, int nops, int subop,
                            int acc_opcode, int allow_acc)
{
    if (nops != 2 || ops[0].kind != OP_IMM || ops[1].kind != OP_REG ||
        ops[1].reg.cls != 0) {
        mas_err(a, "unsupported immediate ALU form");
        return -1;
    }
    mas_val_t v = mas_eval(a, ops[0].expr);
    if (a->err) return -1;
    int size = ops[1].reg.size;
    int rn = ops[1].reg.num & 7;
    if (size == 8) {
        mas_put8(a, 0x80);
        mas_put8(a, (uint8_t)(0xC0 | ((subop & 7) << 3) | rn));
        size_t off = a->sec[a->cur_sec].len;
        mas_emit_imm(a, v.val, v.unresolved, v.uname, 1, off, 1);
        return 0;
    }
    if (mas_fits_i8(v.val) && !v.unresolved) {
        mas_emit_op_prefix(a, size);
        mas_put8(a, 0x83);
        mas_put8(a, (uint8_t)(0xC0 | ((subop & 7) << 3) | rn));
        mas_emit_imm(a, v.val, v.unresolved, v.uname, 1,
                     a->sec[a->cur_sec].len, 0);
        return 0;
    }
    if (allow_acc && rn == 0 && size == 32) {
        mas_emit_op_prefix(a, size);
        mas_put8(a, (uint8_t)acc_opcode);
        size_t off = a->sec[a->cur_sec].len;
        mas_emit_imm(a, v.val, v.unresolved, v.uname, 4, off, 1);
        return 0;
    }
    mas_emit_op_prefix(a, size);
    mas_put8(a, 0x81);
    mas_put8(a, (uint8_t)(0xC0 | ((subop & 7) << 3) | rn));
    size_t off = a->sec[a->cur_sec].len;
    mas_emit_imm(a, v.val, v.unresolved, v.uname, size == 16 ? 2 : 4, off, 1);
    return 0;
}

static int mas_emit_add(mas_t *a, mas_op_t *ops, int nops)
{
    if (nops == 2 && (ops[0].kind == OP_MEM || ops[0].kind == OP_BARE) &&
        ops[1].kind == OP_REG && ops[1].reg.cls == 0) {
        mas_emit_op_prefix(a, ops[1].reg.size);
        mas_put8(a, 0x03);
        return mas_emit_mem(a, &ops[0], ops[1].reg.num, 1);
    }
    return mas_emit_alu_imm(a, ops, nops, 0, 0x05, 0);
}

static int mas_emit_or(mas_t *a, mas_op_t *ops, int nops)
{
    return mas_emit_alu_imm(a, ops, nops, 1, 0x0D, 1);
}

static int mas_emit_test(mas_t *a, mas_op_t *ops, int nops)
{
    if (nops != 2 || ops[0].kind != OP_IMM || ops[1].kind != OP_REG ||
        ops[1].reg.cls != 0) {
        mas_err(a, "unsupported test form");
        return -1;
    }
    mas_val_t v = mas_eval(a, ops[0].expr);
    if (a->err) return -1;
    int size = ops[1].reg.size;
    if (size == 8) {
        mas_put8(a, 0xF6);
        mas_put8(a, (uint8_t)(0xC0 | (ops[1].reg.num & 7)));
        size_t off = a->sec[a->cur_sec].len;
        mas_emit_imm(a, v.val, v.unresolved, v.uname, 1, off, 1);
        return 0;
    }
    mas_emit_op_prefix(a, size);
    mas_put8(a, 0xF7);
    mas_put8(a, (uint8_t)(0xC0 | (ops[1].reg.num & 7)));
    size_t off = a->sec[a->cur_sec].len;
    mas_emit_imm(a, v.val, v.unresolved, v.uname, size == 16 ? 2 : 4, off, 1);
    return 0;
}

static int mas_emit_xor(mas_t *a, mas_op_t *ops, int nops)
{
    if (nops != 2 || ops[0].kind != OP_REG || ops[1].kind != OP_REG ||
        ops[0].reg.cls != 0 || ops[1].reg.cls != 0) {
        mas_err(a, "unsupported xor form");
        return -1;
    }
    mas_emit_op_prefix(a, ops[0].reg.size);
    mas_put8(a, 0x31);
    mas_put8(a, (uint8_t)(0xC0 | ((ops[0].reg.num & 7) << 3) |
                          (ops[1].reg.num & 7)));
    return 0;
}

static int mas_emit_push(mas_t *a, mas_op_t *ops, int nops)
{
    if (nops != 1 || ops[0].kind != OP_REG || ops[0].reg.cls != 0) {
        mas_err(a, "unsupported push form");
        return -1;
    }
    int rn = ops[0].reg.num;
    if (rn >= 8)
        mas_put8(a, 0x41);
    mas_put8(a, (uint8_t)(0x50 + (rn & 7)));
    return 0;
}

static int mas_emit_lgdt(mas_t *a, mas_op_t *ops, int nops)
{
    if (nops != 1 || (ops[0].kind != OP_MEM && ops[0].kind != OP_BARE)) {
        mas_err(a, "unsupported lgdt form");
        return -1;
    }
    mas_put8(a, 0x0F);
    mas_put8(a, 0x01);
    return mas_emit_mem(a, &ops[0], 2, 1);
}

static int mas_emit_jcc(mas_t *a, const char *expr, uint8_t rel8_op,
                        uint8_t rel32_op, int force_rel8)
{
    mas_val_t v = mas_eval(a, expr);
    if (a->err) return -1;
    if (v.unresolved && a->final) {
        mas_err(a, "unresolved branch target");
        return -1;
    }
    uint64_t here = a->sec[a->cur_sec].base + a->sec[a->cur_sec].len;
    int64_t disp = (int64_t)(v.val - (here + 2));
    int use_rel8 = !v.unresolved && mas_fits_i8((uint64_t)disp);
    if (use_rel8) {
        mas_put8(a, rel8_op);
        mas_put8(a, (uint8_t)(int8_t)disp);
    } else if (force_rel8) {
        mas_err(a, "short branch out of range");
        return -1;
    } else {
        int64_t disp32 = (int64_t)(v.val - (here + 6));
        mas_put8(a, 0x0F);
        mas_put8(a, rel32_op);
        mas_put_le32(a, (uint32_t)disp32);
    }
    return 0;
}

static int mas_emit_jmp(mas_t *a, mas_op_t *ops, int nops)
{
    if (nops == 2 && ops[0].kind == OP_IMM && ops[1].kind == OP_IMM) {
        mas_val_t sel = mas_eval(a, ops[0].expr);
        mas_val_t tgt = mas_eval(a, ops[1].expr);
        if (a->err) return -1;
        if ((sel.unresolved || tgt.unresolved) && a->final) {
            mas_err(a, "unresolved far jump operand");
            return -1;
        }
        if (!sel.unresolved && !tgt.unresolved && a->mode == 16 &&
            (tgt.val > 0xFFFF || sel.val > 0xFFFF)) {
            mas_err(a, "far jump operand out of range");
            return -1;
        }
        mas_put8(a, 0xEA);
        if (a->mode == 16)
            mas_put_le16(a, (uint16_t)tgt.val);
        else
            mas_put_le32(a, (uint32_t)tgt.val);
        mas_put_le16(a, (uint16_t)sel.val);
        return 0;
    }
    if (nops == 1 && (ops[0].kind == OP_BARE || ops[0].kind == OP_IMM))
        return mas_emit_jcc(a, ops[0].expr, 0xEB, 0xE9, 0);
    mas_err(a, "unsupported jmp form");
    return -1;
}

static int mas_emit_instruction(mas_t *a, const char *mnem, const char *rest)
{
    if (mas_streq(mnem, "rep")) {
        char ops[4][256];
        int n = mas_split_ops(rest, ops, 4);
        if (n != 1 || !mas_streq(ops[0], "stosl")) {
            mas_err(a, "unsupported rep instruction");
            return -1;
        }
        mas_put8(a, 0xF3);
        mas_put8(a, 0xAB);
        return 0;
    }
    if (mas_streq(mnem, "cli")) { mas_put8(a, 0xFA); return 0; }
    if (mas_streq(mnem, "sti")) { mas_put8(a, 0xFB); return 0; }
    if (mas_streq(mnem, "hlt")) { mas_put8(a, 0xF4); return 0; }
    if (mas_streq(mnem, "ret") || mas_streq(mnem, "retq")) { mas_put8(a, 0xC3); return 0; }
    if (mas_streq(mnem, "cpuid")) { mas_put8(a, 0x0F); mas_put8(a, 0xA2); return 0; }
    if (mas_streq(mnem, "rdmsr")) { mas_put8(a, 0x0F); mas_put8(a, 0x32); return 0; }
    if (mas_streq(mnem, "wrmsr")) { mas_put8(a, 0x0F); mas_put8(a, 0x30); return 0; }

    char ops_s[4][256];
    int nops = mas_split_ops(rest, ops_s, 4);
    mas_op_t ops[4];
    for (int i = 0; i < nops; i++) {
        if (mas_parse_op(a, ops_s[i], &ops[i]) != 0)
            return -1;
    }
    if (mas_streq(mnem, "mov") || mas_streq(mnem, "movl") ||
        mas_streq(mnem, "movq")) {
        int fsz = mas_streq(mnem, "movl") ? 32 : (mas_streq(mnem, "movq") ? 64 : 0);
        return mas_emit_mov(a, ops, nops, fsz);
    }
    if (mas_streq(mnem, "add") || mas_streq(mnem, "addl") ||
        mas_streq(mnem, "addq"))
        return mas_emit_add(a, ops, nops);
    if (mas_streq(mnem, "or") || mas_streq(mnem, "orl") ||
        mas_streq(mnem, "orq"))
        return mas_emit_or(a, ops, nops);
    if (mas_streq(mnem, "test") || mas_streq(mnem, "testl") ||
        mas_streq(mnem, "testq"))
        return mas_emit_test(a, ops, nops);
    if (mas_streq(mnem, "xor") || mas_streq(mnem, "xorl") ||
        mas_streq(mnem, "xorq"))
        return mas_emit_xor(a, ops, nops);
    if (mas_streq(mnem, "push"))
        return mas_emit_push(a, ops, nops);
    if (mas_streq(mnem, "lgdt"))
        return mas_emit_lgdt(a, ops, nops);
    if (mas_streq(mnem, "jmp"))
        return mas_emit_jmp(a, ops, nops);
    if (mas_streq(mnem, "jz") || mas_streq(mnem, "je")) {
        if (nops != 1) { mas_err(a, "jz needs 1 operand"); return -1; }
        return mas_emit_jcc(a, ops[0].expr, 0x74, 0x84, 0);
    }
    if (mas_streq(mnem, "loop")) {
        if (nops != 1) { mas_err(a, "loop needs 1 operand"); return -1; }
        return mas_emit_jcc(a, ops[0].expr, 0xE2, 0, 1);
    }
    if (mas_streq(mnem, "int")) {
        if (nops != 1 || ops[0].kind != OP_IMM) {
            mas_err(a, "int needs immediate");
            return -1;
        }
        mas_val_t v = mas_eval(a, ops[0].expr);
        if (a->err) return -1;
        if (v.unresolved && a->final) {
            mas_err(a, "unresolved int immediate");
            return -1;
        }
        if (!v.unresolved && v.val > 255) {
            mas_err(a, "int immediate out of range");
            return -1;
        }
        mas_put8(a, 0xCD);
        mas_put8(a, (uint8_t)v.val);
        return 0;
    }
    mas_err(a, "unsupported instruction");
    return -1;
}

static int mas_directive(mas_t *a, const char *line)
{
    char dir[32];
    const char *p = line + 1;
    int di = 0;
    while (*p != 0 && !mas_is_space(*p) && *p != ',' && di < 31)
        dir[di++] = *p++;
    dir[di] = 0;
    while (*p == ' ' || *p == '\t')
        p++;
    if (mas_streq(dir, "section")) {
        char name[32];
        int ni = 0;
        while (*p != 0 && !mas_is_space(*p) && *p != ',' && ni < 31)
            name[ni++] = *p++;
        name[ni] = 0;
        int si = mas_sec_find(a, name);
        if (si < 0) { mas_err(a, "unknown section"); return -1; }
        a->cur_sec = si;
        return 0;
    }
    if (mas_streq(dir, "code16")) { a->mode = 16; return 0; }
    if (mas_streq(dir, "code32")) { a->mode = 32; return 0; }
    if (mas_streq(dir, "code64")) { a->mode = 64; return 0; }
    if (mas_streq(dir, "set")) {
        char name[64];
        int ni = 0;
        while (*p != 0 && !mas_is_space(*p) && *p != ',' && ni < 63)
            name[ni++] = *p++;
        name[ni] = 0;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == ',') p++;
        mas_val_t v = mas_eval(a, p);
        if (a->err) return -1;
        if (v.unresolved && a->final) {
            mas_err(a, "unresolved .set expression");
            return -1;
        }
        if (mas_sym_set(a, name, -1, 0, v.val, 1) == NULL)
            return -1;
        return 0;
    }
    if (mas_streq(dir, "align")) {
        mas_val_t v = mas_eval(a, p);
        if (a->err) return -1;
        if (v.unresolved && a->final) {
            mas_err(a, "unresolved .align expression");
            return -1;
        }
        uint64_t n = (!v.unresolved && v.val) ? v.val : 1;
        if (n > (1u << 20) || (n & (n - 1)) != 0) {
            mas_err(a, ".align requires a power of two <= 1MiB");
            return -1;
        }
        mas_sec_t *s = &a->sec[a->cur_sec];
        uint64_t gap = mas_align_up(s->len, n) - s->len;
        int is_code = mas_streq(s->name, ".bootstrap_code") ||
                      mas_streq(s->name, ".trampoline_code");
        if (s->nobits || !is_code) {
            for (uint64_t i = 0; i < gap; i++)
                if (mas_put8(a, 0) != 0) return -1;
        } else {
            while (gap > 0) {
                if (gap >= 4) {
                    mas_put8(a, 0x0F); mas_put8(a, 0x1F);
                    mas_put8(a, 0x40); mas_put8(a, 0x00);
                    gap -= 4;
                } else if (gap == 3) {
                    mas_put8(a, 0x0F); mas_put8(a, 0x1F); mas_put8(a, 0x00);
                    gap -= 3;
                } else if (gap == 2) {
                    mas_put8(a, 0x66); mas_put8(a, 0x90);
                    gap -= 2;
                } else {
                    mas_put8(a, 0x90);
                    gap--;
                }
            }
        }
        return 0;
    }
    if (mas_streq(dir, "long") || mas_streq(dir, "word") ||
        mas_streq(dir, "byte")) {
        int size = mas_streq(dir, "long") ? 4 :
                   (mas_streq(dir, "word") ? 2 : 1);
        const char *q = p;
        while (*q != 0) {
            char expr[256];
            int ei = 0;
            int depth = 0;
            while (*q != 0) {
                if (*q == '(') depth++;
                else if (*q == ')' && depth > 0) depth--;
                if (*q == ',' && depth == 0)
                    break;
                if (ei < 255) expr[ei++] = *q;
                q++;
            }
            expr[ei] = 0;
            mas_trim(expr);
            mas_val_t v = mas_eval(a, expr);
            if (a->err) return -1;
            size_t off = a->sec[a->cur_sec].len;
            mas_emit_imm(a, v.val, v.unresolved, v.uname, size, off, size == 4);
            if (*q == ',') q++;
        }
        return 0;
    }
    if (mas_streq(dir, "skip") || mas_streq(dir, "space")) {
        mas_val_t v = mas_eval(a, p);
        if (a->err) return -1;
        uint64_t n = v.val;
        if (n > 1024 * 1024) { mas_err(a, "skip too large"); return -1; }
        for (uint64_t i = 0; i < n; i++)
            if (mas_put8(a, 0) != 0) return -1;
        return 0;
    }
    if (mas_streq(dir, "global") || mas_streq(dir, "type") ||
        mas_streq(dir, "size"))
        return 0;
    mas_err(a, "unsupported directive");
    return -1;
}

static int mas_assemble_line(mas_t *a, char *line)
{
    mas_trim(line);
    if (line[0] == 0)
        return 0;
    char *hash = NULL;
    for (char *p = line; *p != 0; p++) {
        if (*p == '#') { hash = p; break; }
    }
    if (hash != NULL)
        *hash = 0;
    mas_trim(line);
    if (line[0] == 0)
        return 0;

    // Labels (possibly multiple on a line).
    for (;;) {
        char *colon = NULL;
        for (char *p = line; *p != 0; p++) {
            if (*p == ':') { colon = p; break; }
            if (mas_is_space(*p)) break;
        }
        if (colon == NULL)
            break;
        *colon = 0;
        char label[64];
        int n = 0;
        while (line[n] != 0 && n < 63) {
            label[n] = line[n];
            n++;
        }
        label[n] = 0;
        mas_trim(label);
        if (label[0] == 0) { mas_err(a, "empty label"); return -1; }
        mas_sec_t *s = &a->sec[a->cur_sec];
        if (mas_sym_set(a, label, a->cur_sec, s->len,
                        s->base + s->len, 0) == NULL)
            return -1;
        char *rest = colon + 1;
        mas_trim(rest);
        int i = 0;
        while (rest[i] != 0) { line[i] = rest[i]; i++; }
        line[i] = 0;
        if (line[0] == 0)
            return 0;
    }

    if (line[0] == '.')
        return mas_directive(a, line);

    char mnem[32];
    int mi = 0;
    const char *p = line;
    while (*p != 0 && !mas_is_space(*p) && *p != ',' && mi < 31)
        mnem[mi++] = *p++;
    mnem[mi] = 0;
    while (*p == ' ' || *p == '\t')
        p++;
    return mas_emit_instruction(a, mnem, p);
}

static int mas_macro_find(mas_t *a, const char *name)
{
    for (int i = 0; i < a->nmacros; i++)
        if (mas_streq(a->macros[i], name))
            return 1;
    return 0;
}

static void mas_macro_add(mas_t *a, const char *name)
{
    if (mas_macro_find(a, name) || a->nmacros >= 16)
        return;
    int i = 0;
    while (name[i] != 0 && i < 31) {
        a->macros[a->nmacros][i] = name[i];
        i++;
    }
    a->macros[a->nmacros][i] = 0;
    a->nmacros++;
}

static int mas_cond_active(mas_t *a)
{
    if (a->cond_sp <= 0)
        return 1;
    return a->cond_active[a->cond_sp - 1];
}

static int mas_eval_pp_cond(mas_t *a, const char *expr)
{
    while (*expr == ' ' || *expr == '\t') expr++;
    if (strncmp(expr, "defined", 7) == 0) {
        expr += 7;
        while (*expr == ' ' || *expr == '\t') expr++;
        int paren = 0;
        if (*expr == '(') { paren = 1; expr++; }
        while (*expr == ' ' || *expr == '\t') expr++;
        char name[64];
        int n = 0;
        while (mas_is_ident_char(*expr) && n < 63)
            name[n++] = *expr++;
        name[n] = 0;
        (void)paren;
        return mas_macro_find(a, name);
    }
    if (strncmp(expr, "0", 1) == 0)
        return 0;
    if (strncmp(expr, "1", 1) == 0)
        return 1;
    return 0;
}

// Returns 1 if line was a preprocessor directive handled (or skipped), 0 if
// it should be assembled normally, -1 on error.
static int mas_pp_line(mas_t *a, const char *line)
{
    const char *p = line;
    while (*p == ' ' || *p == '\t') p++;
    if (*p != '#')
        return 0;
    p++;
    while (*p == ' ' || *p == '\t') p++;
    char kw[32];
    int n = 0;
    while ((*p >= 'a' && *p <= 'z') && n < 31)
        kw[n++] = *p++;
    kw[n] = 0;
    while (*p == ' ' || *p == '\t') p++;
    if (mas_streq(kw, "ifdef") || mas_streq(kw, "ifndef") || mas_streq(kw, "if")) {
        int parent = mas_cond_active(a);
        int cond = 0;
        if (mas_streq(kw, "ifdef") || mas_streq(kw, "ifndef")) {
            char name[64];
            int ni = 0;
            while (mas_is_ident_char(*p) && ni < 63) name[ni++] = *p++;
            name[ni] = 0;
            cond = mas_macro_find(a, name);
            if (mas_streq(kw, "ifndef")) cond = !cond;
        } else {
            cond = mas_eval_pp_cond(a, p);
        }
        if (a->cond_sp >= 16) {
            mas_err(a, "conditional nesting too deep");
            return -1;
        }
        a->cond_parent[a->cond_sp] = parent;
        a->cond_active[a->cond_sp] = parent && cond;
        a->cond_taken[a->cond_sp] = parent && cond;
        a->cond_sp++;
        return 1;
    }
    if (mas_streq(kw, "elif")) {
        if (a->cond_sp <= 0) { mas_err(a, "unmatched #elif"); return -1; }
        int idx = a->cond_sp - 1;
        int cond = mas_eval_pp_cond(a, p);
        int parent = a->cond_parent[idx];
        a->cond_active[idx] = parent && !a->cond_taken[idx] && cond;
        if (a->cond_active[idx]) a->cond_taken[idx] = 1;
        return 1;
    }
    if (mas_streq(kw, "else")) {
        if (a->cond_sp <= 0) { mas_err(a, "unmatched #else"); return -1; }
        int idx = a->cond_sp - 1;
        a->cond_active[idx] = a->cond_parent[idx] && !a->cond_taken[idx];
        a->cond_taken[idx] = 1;
        return 1;
    }
    if (mas_streq(kw, "endif")) {
        if (a->cond_sp <= 0) { mas_err(a, "unmatched #endif"); return -1; }
        a->cond_sp--;
        return 1;
    }
    if (!mas_cond_active(a))
        return 1;
    if (mas_streq(kw, "define")) {
        char name[32];
        int ni = 0;
        while (mas_is_ident_char(*p) && ni < 31) name[ni++] = *p++;
        name[ni] = 0;
        mas_macro_add(a, name);
        return 1;
    }
    if (mas_streq(kw, "error")) {
        mas_err(a, "#error");
        return -1;
    }
    // Unknown '#' line is a normal assembly comment.
    return 0;
}

static int mas_assemble_text(mas_t *a, const char *src)
{
    char line[MAS_LINE];
    const char *p = src;
    while (*p != 0) {
        int n = 0;
        while (*p != 0 && *p != '\n') {
            if (n < MAS_LINE - 1)
                line[n++] = *p;
            p++;
        }
        if (*p == '\n')
            p++;
        line[n] = 0;
        a->line_no++;
        int pp = mas_pp_line(a, line);
        if (pp < 0 || a->err)
            return -1;
        if (pp == 0) {
            if (!mas_cond_active(a))
                continue;
            if (mas_assemble_line(a, line) != 0)
                return -1;
            if (a->err)
                return -1;
        }
    }
    return 0;
}

static void mas_free_sections(mas_t *a)
{
    for (int i = 0; i < a->nsec; i++) {
        free(a->sec[i].buf);
        a->sec[i].buf = NULL;
        a->sec[i].len = 0;
        a->sec[i].cap = 0;
    }
}

int tinycc_assemble_boot(const char *boot_src, const char *tramp_src,
                         tinycc_asm_result_t *out)
{
    if (out == NULL || boot_src == NULL || tramp_src == NULL)
        return -1;
    memset(out, 0, sizeof(*out));
    mas_t *a = (mas_t *)malloc(sizeof(mas_t));
    if (a == NULL)
        return -1;
    memset(a, 0, sizeof(*a));
    mas_macro_add(a, "MULTIBOOT2");
    mas_sec_add(a, ".bootstrap_code", 0x100000, 0, 1, 0);
    mas_sec_add(a, ".bootstrap_stack", 0x101000, 0, 0, 1);
    mas_sec_add(a, ".trampoline_code", 0xf000, 1, 1, 0);
    mas_sec_add(a, ".multiboot", 0, 1, 1, 0);
    mas_sec_add(a, ".trampoline_data", 0, 1, 1, 0);
    mas_sec_add(a, ".trampoline_stack", 0x10000, 1, 0, 1);
    int boot_sec = mas_sec_find(a, ".bootstrap_code");
    int bstack_sec = mas_sec_find(a, ".bootstrap_stack");
    int tcode_sec = mas_sec_find(a, ".trampoline_code");
    int multi_sec = mas_sec_find(a, ".multiboot");
    int tdata_sec = mas_sec_find(a, ".trampoline_data");
    int tstack_sec = mas_sec_find(a, ".trampoline_stack");

    size_t prev_len[MAS_MAX_SECTIONS];
    memset(prev_len, 0, sizeof(prev_len));
    int stable = 0;
    int converged = 0;
    for (int iter = 0; iter < 12 && !stable; iter++) {
        a->pass = iter;
        a->final = 0;
        a->err = 0;
        a->errmsg[0] = 0;
        a->line_no = 0;
        a->mode = 32;
        a->cur_sec = boot_sec;
        a->nrel = 0;
        mas_free_sections(a);
        for (int i = 0; i < a->nsec; i++)
            a->sec[i].len = 0;
        a->sec[tcode_sec].base = 0xf000;
        a->sec[multi_sec].base = mas_align_up(a->sec[tcode_sec].base + prev_len[tcode_sec], 8);
        a->sec[tdata_sec].base = mas_align_up(a->sec[multi_sec].base + prev_len[multi_sec], 8);
        a->cond_sp = 0;
        if (mas_assemble_text(a, boot_src) != 0) {
            break;
        }
        a->cond_sp = 0;
        if (mas_assemble_text(a, tramp_src) != 0) {
            break;
        }
        stable = 1;
        for (int i = 0; i < a->nsec; i++) {
            if (a->sec[i].len != prev_len[i])
                stable = 0;
        }
        for (int i = 0; i < a->nsec; i++)
            prev_len[i] = a->sec[i].len;
        if (stable)
            converged = 1;
    }
    if (!a->err && !converged) {
        mas_err(a, "assembly did not converge");
    }
    if (!a->err) {
        a->pass++;
        a->final = 1;
        a->err = 0;
        a->errmsg[0] = 0;
        a->line_no = 0;
        a->mode = 32;
        a->cur_sec = boot_sec;
        a->nrel = 0;
        // Keep the symbol table from the last pass for forward references.
        mas_free_sections(a);
        for (int i = 0; i < a->nsec; i++)
            a->sec[i].len = 0;
        a->sec[tcode_sec].base = 0xf000;
        a->sec[multi_sec].base = mas_align_up(a->sec[tcode_sec].base + prev_len[tcode_sec], 8);
        a->sec[tdata_sec].base = mas_align_up(a->sec[multi_sec].base + prev_len[multi_sec], 8);
        a->cond_sp = 0;
        if (mas_assemble_text(a, boot_src) != 0) {
            // error already recorded
        } else {
            a->cond_sp = 0;
            if (mas_assemble_text(a, tramp_src) != 0) {
                // error already recorded
            }
        }
    }
    if (a->err) {
        out->err_line = a->err_line;
        int i = 0;
        while (a->errmsg[i] != 0 && i < 127) {
            out->err[i] = a->errmsg[i];
            i++;
        }
        out->err[i] = 0;
        mas_free_sections(a);
        free(a);
        return -1;
    }

    mas_sec_t *bc = &a->sec[boot_sec];
    mas_sec_t *tc = &a->sec[tcode_sec];
    mas_sec_t *mb = &a->sec[multi_sec];
    mas_sec_t *td = &a->sec[tdata_sec];
    if (bc->len > 0x1000 || tc->base < 0xf000 ||
        tc->base + tc->len > mb->base ||
        mb->base + mb->len > td->base ||
        td->base + td->len > 0x10000) {
        mas_err(a, "assembled section layout overflows reserved region");
        out->err_line = a->err_line;
        int ei = 0;
        while (a->errmsg[ei] != 0 && ei < 127) { out->err[ei] = a->errmsg[ei]; ei++; }
        out->err[ei] = 0;
        mas_free_sections(a);
        free(a);
        return -1;
    }
    out->boot_len = bc->len;
    out->boot = (uint8_t *)malloc(bc->len ? bc->len : 1);
    if (out->boot == NULL) {
        mas_free_sections(a);
        free(a);
        return -1;
    }
    if (bc->len)
        memcpy(out->boot, bc->buf, bc->len);
    mas_sym_t *start = mas_sym_find(a, "_start");
    if (start == NULL) {
        mas_err(a, "missing _start symbol");
        out->err_line = a->err_line;
        int ei = 0;
        while (a->errmsg[ei] != 0 && ei < 127) { out->err[ei] = a->errmsg[ei]; ei++; }
        out->err[ei] = 0;
        free(out->boot);
        out->boot = NULL;
        mas_free_sections(a);
        free(a);
        return -1;
    }
    out->entry = start->val;
    out->trampoline_code_len = tc->len;
    out->multiboot_off = (size_t)(mb->base - 0xf000);
    out->multiboot_len = mb->len;
    out->trampoline_data_off = (size_t)(td->base - 0xf000);
    out->trampoline_data_len = td->len;

    uint64_t tramp_end = td->base + td->len;
    if (tramp_end < 0xf000)
        tramp_end = 0xf000;
    out->tramp_len = (size_t)(tramp_end - 0xf000);
    out->tramp = (uint8_t *)malloc(out->tramp_len ? out->tramp_len : 1);
    if (out->tramp == NULL) {
        free(out->boot);
        out->boot = NULL;
        mas_free_sections(a);
        free(a);
        return -1;
    }
    memset(out->tramp, 0, out->tramp_len);
    memcpy(out->tramp + (size_t)(tc->base - 0xf000), tc->buf, tc->len);
    memcpy(out->tramp + (size_t)(mb->base - 0xf000), mb->buf, mb->len);
    memcpy(out->tramp + (size_t)(td->base - 0xf000), td->buf, td->len);

    if (a->nrel > 0) {
        out->relocs = (tinycc_asm_reloc_t *)malloc((size_t)a->nrel * sizeof(tinycc_asm_reloc_t));
        if (out->relocs == NULL) {
            free(out->boot); free(out->tramp);
            out->boot = NULL; out->tramp = NULL;
            mas_free_sections(a);
            free(a);
            return -1;
        }
        memcpy(out->relocs, a->rel, (size_t)a->nrel * sizeof(tinycc_asm_reloc_t));
        out->nrelocs = a->nrel;
    }
    // stack sections are intentionally not emitted into the two blobs; the
    // image builder reserves their fixed NOBITS/stack regions.
    (void)bstack_sec;
    (void)tstack_sec;
    mas_free_sections(a);
    free(a);
    return 0;
}

void tinycc_asm_result_free(tinycc_asm_result_t *res)
{
    if (res == NULL)
        return;
    free(res->boot);
    free(res->tramp);
    free(res->relocs);
    memset(res, 0, sizeof(*res));
}
