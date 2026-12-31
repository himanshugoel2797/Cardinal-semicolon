// Copyright (c) 2026 Himanshu Goel
// MIT License
//
// Forth: a compact in-OS stack language runtime. Third self-hosting-adjacent
// experiment: an extensible runtime with colon definitions and compile-time
// control words, small enough to audit at a glance.

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <types.h>

#include "forth.h"

#define MAX_WORDS 64
#define MAX_CODE 64
#define DATA_CELLS 1024
#define STACK_SIZE 256
#define RSTACK_SIZE 64
#define OUT_SIZE 1024

enum { WK_BUILTIN = 1, WK_COLON = 2, WK_VARIABLE = 3, WK_CONSTANT = 4 };
enum { OP_LIT = -1, OP_BRANCH = -2, OP_ZBRANCH = -3, OP_PRINTSTR = -4 };
enum { CK_IF = 1, CK_ELSE = 2, CK_BEGIN = 3, CK_WHILE = 4 };

typedef struct {
    int op;
    int64_t val;
} instr_t;

typedef struct {
    char name[32];
    int kind;
    int (*fn)(forth_t *);
    instr_t code[MAX_CODE];
    int code_len;
    int64_t value;
    int addr;
} word_t;

struct forth {
    int64_t stack[STACK_SIZE];
    int sp;
    int64_t rstack[RSTACK_SIZE];
    int rsp;
    int64_t data[DATA_CELLS];
    int here;
    word_t words[MAX_WORDS];
    int nwords;
    int compiling;
    int cur_def;
    int ctrl_kind[32];
    int ctrl_idx[32];
    int ctrl_sp;
    char out[OUT_SIZE];
    int out_len;
    int err;
    char errmsg[96];
    char *strs[64];
    int nstrs;
};

static int fail(forth_t *f, const char *msg)
{
    f->err = 1;
    int i = 0;
    if (msg != NULL) {
        while (msg[i] != 0 && i < (int)sizeof(f->errmsg) - 1) {
            f->errmsg[i] = msg[i];
            i++;
        }
    }
    f->errmsg[i] = 0;
    return -1;
}

static int push(forth_t *f, int64_t v)
{
    if (f->sp >= STACK_SIZE)
        return fail(f, "stack overflow");
    f->stack[f->sp++] = v;
    return 0;
}

static int pop(forth_t *f, int64_t *out)
{
    if (f->sp <= 0)
        return fail(f, "stack underflow");
    *out = f->stack[--f->sp];
    return 0;
}

static void out_char(forth_t *f, char c)
{
    if (f->out_len < OUT_SIZE - 1) {
        f->out[f->out_len++] = c;
        f->out[f->out_len] = 0;
    }
}

static void out_num(forth_t *f, int64_t v)
{
    char buf[32];
    int i = (int)sizeof(buf) - 1;
    buf[i] = 0;
    uint64_t u;
    bool neg = v < 0;
    if (neg)
        u = (uint64_t)(-(v + 1)) + 1;
    else
        u = (uint64_t)v;
    if (u == 0)
        buf[--i] = '0';
    while (u > 0 && i > 0) {
        buf[--i] = (char)('0' + (u % 10));
        u /= 10;
    }
    if (neg && i > 0)
        buf[--i] = '-';
    for (const char *p = &buf[i]; *p != 0; p++)
        out_char(f, *p);
}

// ---- stack / arithmetic builtins -----------------------------------------

static int bi_dup(forth_t *f) { if (f->sp < 1) return fail(f, "stack underflow"); return push(f, f->stack[f->sp - 1]); }
static int bi_drop(forth_t *f) { int64_t a; return pop(f, &a); }
static int bi_swap(forth_t *f) { int64_t b, a; if (pop(f, &b) || pop(f, &a)) return -1; if (push(f, b) || push(f, a)) return -1; return 0; }
static int bi_over(forth_t *f) { if (f->sp < 2) return fail(f, "stack underflow"); return push(f, f->stack[f->sp - 2]); }
static int bi_rot(forth_t *f) { int64_t c, b, a; if (pop(f, &c) || pop(f, &b) || pop(f, &a)) return -1; if (push(f, b) || push(f, c) || push(f, a)) return -1; return 0; }
static int bi_mrot(forth_t *f) { int64_t c, b, a; if (pop(f, &c) || pop(f, &b) || pop(f, &a)) return -1; if (push(f, c) || push(f, a) || push(f, b)) return -1; return 0; }
static int bi_nip(forth_t *f) { int64_t b, a; if (pop(f, &b) || pop(f, &a)) return -1; return push(f, b); }
static int bi_tuck(forth_t *f) { int64_t b, a; if (pop(f, &b) || pop(f, &a)) return -1; if (push(f, b) || push(f, a) || push(f, b)) return -1; return 0; }
static int bi_2dup(forth_t *f)
{
    if (f->sp < 2) return fail(f, "stack underflow");
    int64_t a = f->stack[f->sp - 2], b = f->stack[f->sp - 1];
    if (push(f, a) || push(f, b)) return -1;
    return 0;
}
static int bi_2drop(forth_t *f)
{
    if (f->sp < 2) return fail(f, "stack underflow");
    f->sp -= 2;
    return 0;
}
static int bi_2swap(forth_t *f)
{
    if (f->sp < 4) return fail(f, "stack underflow");
    int64_t a = f->stack[f->sp - 4], b = f->stack[f->sp - 3];
    int64_t c = f->stack[f->sp - 2], d = f->stack[f->sp - 1];
    f->stack[f->sp - 4] = c; f->stack[f->sp - 3] = d;
    f->stack[f->sp - 2] = a; f->stack[f->sp - 1] = b;
    return 0;
}
static int bi_pick(forth_t *f)
{
    int64_t n;
    if (pop(f, &n)) return -1;
    if (n < 0 || n >= f->sp) return fail(f, "pick out of range");
    return push(f, f->stack[f->sp - 1 - (int)n]);
}
static int bi_qdup(forth_t *f) { if (f->sp < 1) return fail(f, "stack underflow"); if (f->stack[f->sp - 1] != 0) return push(f, f->stack[f->sp - 1]); return 0; }
static int bi_depth(forth_t *f) { return push(f, f->sp); }

static int bi_add(forth_t *f) { int64_t b, a; if (pop(f, &b) || pop(f, &a)) return -1; return push(f, a + b); }
static int bi_sub(forth_t *f) { int64_t b, a; if (pop(f, &b) || pop(f, &a)) return -1; return push(f, a - b); }
static int bi_mul(forth_t *f) { int64_t b, a; if (pop(f, &b) || pop(f, &a)) return -1; return push(f, a * b); }
static int bi_div(forth_t *f) { int64_t b, a; if (pop(f, &b) || pop(f, &a)) return -1; if (b == 0) return fail(f, "division by zero"); if (a == (int64_t)((uint64_t)1 << 63) && b == -1) return fail(f, "division overflow"); return push(f, a / b); }
static int bi_mod(forth_t *f) { int64_t b, a; if (pop(f, &b) || pop(f, &a)) return -1; if (b == 0) return fail(f, "division by zero"); if (a == (int64_t)((uint64_t)1 << 63) && b == -1) return push(f, 0); return push(f, a % b); }
static int bi_divmod(forth_t *f) { int64_t b, a; if (pop(f, &b) || pop(f, &a)) return -1; if (b == 0) return fail(f, "division by zero"); if (a == (int64_t)((uint64_t)1 << 63) && b == -1) { if (push(f, 0) || push(f, a)) return -1; return 0; } int64_t q = a / b, r = a % b; if (push(f, r) || push(f, q)) return -1; return 0; }
static int bi_negate(forth_t *f) { int64_t a; if (pop(f, &a)) return -1; return push(f, -a); }
static int bi_abs(forth_t *f) { int64_t a; if (pop(f, &a)) return -1; return push(f, a < 0 ? -a : a); }
static int bi_inc(forth_t *f) { int64_t a; if (pop(f, &a)) return -1; return push(f, a + 1); }
static int bi_dec(forth_t *f) { int64_t a; if (pop(f, &a)) return -1; return push(f, a - 1); }
static int bi_min(forth_t *f) { int64_t b, a; if (pop(f, &b) || pop(f, &a)) return -1; return push(f, a < b ? a : b); }
static int bi_max(forth_t *f) { int64_t b, a; if (pop(f, &b) || pop(f, &a)) return -1; return push(f, a > b ? a : b); }

static int bi_eq(forth_t *f) { int64_t b, a; if (pop(f, &b) || pop(f, &a)) return -1; return push(f, a == b); }
static int bi_ne(forth_t *f) { int64_t b, a; if (pop(f, &b) || pop(f, &a)) return -1; return push(f, a != b); }
static int bi_lt(forth_t *f) { int64_t b, a; if (pop(f, &b) || pop(f, &a)) return -1; return push(f, a < b); }
static int bi_gt(forth_t *f) { int64_t b, a; if (pop(f, &b) || pop(f, &a)) return -1; return push(f, a > b); }
static int bi_le(forth_t *f) { int64_t b, a; if (pop(f, &b) || pop(f, &a)) return -1; return push(f, a <= b); }
static int bi_ge(forth_t *f) { int64_t b, a; if (pop(f, &b) || pop(f, &a)) return -1; return push(f, a >= b); }
static int bi_zeq(forth_t *f) { int64_t a; if (pop(f, &a)) return -1; return push(f, a == 0); }
static int bi_zlt(forth_t *f) { int64_t a; if (pop(f, &a)) return -1; return push(f, a < 0); }
static int bi_zgt(forth_t *f) { int64_t a; if (pop(f, &a)) return -1; return push(f, a > 0); }

static int bi_and(forth_t *f) { int64_t b, a; if (pop(f, &b) || pop(f, &a)) return -1; return push(f, a & b); }
static int bi_or(forth_t *f) { int64_t b, a; if (pop(f, &b) || pop(f, &a)) return -1; return push(f, a | b); }
static int bi_xor(forth_t *f) { int64_t b, a; if (pop(f, &b) || pop(f, &a)) return -1; return push(f, a ^ b); }
static int bi_invert(forth_t *f) { int64_t a; if (pop(f, &a)) return -1; return push(f, ~a); }
static int bi_lshift(forth_t *f) { int64_t b, a; if (pop(f, &b) || pop(f, &a)) return -1; return push(f, (int64_t)((uint64_t)a << ((uint64_t)b & 63))); }
static int bi_rshift(forth_t *f) { int64_t b, a; if (pop(f, &b) || pop(f, &a)) return -1; return push(f, (int64_t)((uint64_t)a >> ((uint64_t)b & 63))); }

static int bi_fetch(forth_t *f) { int64_t a; if (pop(f, &a)) return -1; if (a < 0 || a >= DATA_CELLS) return fail(f, "bad address"); return push(f, f->data[a]); }
static int bi_store(forth_t *f) { int64_t a, v; if (pop(f, &a) || pop(f, &v)) return -1; if (a < 0 || a >= DATA_CELLS) return fail(f, "bad address"); f->data[a] = v; return 0; }
static int bi_addstore(forth_t *f) { int64_t a, v; if (pop(f, &a) || pop(f, &v)) return -1; if (a < 0 || a >= DATA_CELLS) return fail(f, "bad address"); f->data[a] += v; return 0; }
static int bi_cfetch(forth_t *f) { int64_t a; if (pop(f, &a)) return -1; if (a < 0 || a >= DATA_CELLS * 8) return fail(f, "bad address"); return push(f, ((uint8_t *)f->data)[a]); }
static int bi_cstore(forth_t *f) { int64_t a, v; if (pop(f, &a) || pop(f, &v)) return -1; if (a < 0 || a >= DATA_CELLS * 8) return fail(f, "bad address"); ((uint8_t *)f->data)[a] = (uint8_t)v; return 0; }

static int bi_emit(forth_t *f) { int64_t a; if (pop(f, &a)) return -1; out_char(f, (char)a); return 0; }
static int bi_dot(forth_t *f) { int64_t a; if (pop(f, &a)) return -1; out_num(f, a); out_char(f, ' '); return 0; }
static int bi_cr(forth_t *f) { out_char(f, '\n'); return 0; }
static int bi_space(forth_t *f) { out_char(f, ' '); return 0; }
static int bi_dots(forth_t *f) { out_char(f, '<'); out_num(f, f->sp); out_char(f, '>'); out_char(f, ' '); for (int i = 0; i < f->sp; i++) { out_num(f, f->stack[i]); out_char(f, ' '); } return 0; }

static int bi_tor(forth_t *f) { int64_t a; if (pop(f, &a)) return -1; if (f->rsp >= RSTACK_SIZE) return fail(f, "return stack overflow"); f->rstack[f->rsp++] = a; return 0; }
static int bi_fromr(forth_t *f) { if (f->rsp <= 0) return fail(f, "return stack underflow"); return push(f, f->rstack[--f->rsp]); }
static int bi_rfetch(forth_t *f) { if (f->rsp <= 0) return fail(f, "return stack underflow"); return push(f, f->rstack[f->rsp - 1]); }

static int bi_words(forth_t *f)
{
    for (int i = 0; i < f->nwords; i++) {
        for (const char *p = f->words[i].name; *p != 0; p++)
            out_char(f, *p);
        out_char(f, ' ');
    }
    return 0;
}

static int bi_here(forth_t *f) { return push(f, f->here); }
static int bi_comma(forth_t *f) { int64_t v; if (pop(f, &v)) return -1; if (f->here >= DATA_CELLS) return fail(f, "data space full"); f->data[f->here++] = v; return 0; }
static int bi_allot(forth_t *f) { int64_t n; if (pop(f, &n)) return -1; if (n < 0 || f->here + n > DATA_CELLS) return fail(f, "data space overflow"); for (int64_t i = 0; i < n; i++) f->data[f->here + i] = 0; f->here += (int)n; return 0; }

// ---- dictionary -----------------------------------------------------------

static int find_word(forth_t *f, const char *name)
{
    for (int i = f->nwords - 1; i >= 0; i--)
        if (strcmp(f->words[i].name, name) == 0)
            return i;
    return -1;
}

static int add_word(forth_t *f, const char *name, int kind)
{
    if (f->nwords >= MAX_WORDS)
        return fail(f, "dictionary full");
    word_t *w = &f->words[f->nwords];
    memset(w, 0, sizeof(*w));
    int n = (int)strlen(name);
    if (n > (int)sizeof(w->name) - 1)
        return fail(f, "word name too long");
    for (int i = 0; i <= n; i++)
        w->name[i] = name[i];
    w->kind = kind;
    w->addr = -1;
    return f->nwords++;
}

static int exec_word(forth_t *f, int idx, int depth);

static int add_forth_string(forth_t *f, const char *s, int len)
{
    if (f->nstrs >= 64)
        return -1;
    char *copy = (char *)malloc((size_t)len + 1);
    if (copy == NULL)
        return -1;
    for (int i = 0; i < len; i++)
        copy[i] = s[i];
    copy[len] = 0;
    f->strs[f->nstrs] = copy;
    return f->nstrs++;
}

static int exec_colon(forth_t *f, word_t *w, int depth)
{
    int pc = 0;
    while (pc < w->code_len) {
        instr_t *in = &w->code[pc];
        if (in->op == OP_LIT) {
            if (push(f, in->val)) return -1;
            pc++;
        } else if (in->op == OP_PRINTSTR) {
            if (in->val < 0 || in->val >= f->nstrs) return fail(f, "bad string");
            const char *s = f->strs[in->val];
            for (int i = 0; s[i] != 0; i++)
                out_char(f, s[i]);
            pc++;
        } else if (in->op == OP_BRANCH) {
            if (in->val < 0 || in->val > w->code_len) return fail(f, "bad branch");
            pc = (int)in->val;
        } else if (in->op == OP_ZBRANCH) {
            int64_t c;
            if (pop(f, &c)) return -1;
            if (c == 0) {
                if (in->val < 0 || in->val > w->code_len) return fail(f, "bad branch");
                pc = (int)in->val;
            } else {
                pc++;
            }
        } else {
            if (exec_word(f, in->op, depth + 1) != 0) return -1;
            pc++;
        }
    }
    return 0;
}

static int exec_word(forth_t *f, int idx, int depth)
{
    if (depth > 64)
        return fail(f, "recursion too deep");
    if (idx < 0 || idx >= f->nwords)
        return fail(f, "bad word");
    word_t *w = &f->words[idx];
    switch (w->kind) {
    case WK_BUILTIN:
        return w->fn(f);
    case WK_COLON:
        return exec_colon(f, w, depth);
    case WK_VARIABLE:
        return push(f, w->addr);
    case WK_CONSTANT:
        return push(f, w->value);
    default:
        return fail(f, "bad word kind");
    }
}

// ---- tokenizer / evaluator ------------------------------------------------

typedef struct {
    const char *p;
} tok_t;

static int next_token(tok_t *t, char *buf, int cap)
{
    for (;;) {
        while (*t->p == ' ' || *t->p == '\t' || *t->p == '\r' || *t->p == '\n')
            t->p++;
        if (*t->p == '\\') {
            while (*t->p != 0 && *t->p != '\n') t->p++;
            continue;
        }
        if (*t->p == '(') {
            t->p++;
            while (*t->p != 0 && *t->p != ')') t->p++;
            if (*t->p == ')') t->p++;
            continue;
        }
        break;
    }
    if (*t->p == 0)
        return 0;
    int n = 0;
    while (*t->p != 0 && *t->p != ' ' && *t->p != '\t' && *t->p != '\r' && *t->p != '\n') {
        if (n < cap - 1)
            buf[n++] = *t->p;
        t->p++;
    }
    buf[n] = 0;
    return n;
}

static int parse_number(const char *s, int64_t *out)
{
    const char *p = s;
    bool neg = false;
    if (*p == '-') { neg = true; p++; }
    if (*p == 0) return 0;
    uint64_t v = 0;
    if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
        p += 2;
        if (*p == 0) return 0;
        while (*p != 0) {
            int d;
            if (*p >= '0' && *p <= '9') d = *p - '0';
            else if (*p >= 'a' && *p <= 'f') d = *p - 'a' + 10;
            else if (*p >= 'A' && *p <= 'F') d = *p - 'A' + 10;
            else return 0;
            v = v * 16 + (uint64_t)d;
            p++;
        }
    } else {
        while (*p != 0) {
            if (*p < '0' || *p > '9') return 0;
            v = v * 10 + (uint64_t)(*p - '0');
            p++;
        }
    }
    *out = neg ? -(int64_t)v : (int64_t)v;
    return 1;
}

static int emit_instr(forth_t *f, int op, int64_t val)
{
    if (!f->compiling || f->cur_def < 0)
        return fail(f, "not compiling");
    word_t *w = &f->words[f->cur_def];
    if (w->code_len >= MAX_CODE)
        return fail(f, "definition too long");
    w->code[w->code_len].op = op;
    w->code[w->code_len].val = val;
    w->code_len++;
    return 0;
}

static void push_ctrl(forth_t *f, int kind, int idx)
{
    if (f->ctrl_sp < 32) {
        f->ctrl_kind[f->ctrl_sp] = kind;
        f->ctrl_idx[f->ctrl_sp] = idx;
        f->ctrl_sp++;
    }
}

static int compile_control(forth_t *f, const char *tok)
{
    word_t *w = &f->words[f->cur_def];
    if (strcmp(tok, "if") == 0) {
        int idx = w->code_len;
        if (emit_instr(f, OP_ZBRANCH, 0) != 0) return -1;
        push_ctrl(f, CK_IF, idx);
        return 0;
    }
    if (strcmp(tok, "else") == 0) {
        if (f->ctrl_sp <= 0 || f->ctrl_kind[f->ctrl_sp - 1] != CK_IF)
            return fail(f, "else without if");
        int if_idx = f->ctrl_idx[f->ctrl_sp - 1];
        int br_idx = w->code_len;
        if (emit_instr(f, OP_BRANCH, 0) != 0) return -1;
        w->code[if_idx].val = w->code_len; // else body starts after branch
        f->ctrl_kind[f->ctrl_sp - 1] = CK_ELSE;
        f->ctrl_idx[f->ctrl_sp - 1] = br_idx;
        return 0;
    }
    if (strcmp(tok, "then") == 0) {
        if (f->ctrl_sp <= 0) return fail(f, "then without if");
        int kind = f->ctrl_kind[f->ctrl_sp - 1];
        int idx = f->ctrl_idx[f->ctrl_sp - 1];
        if (kind != CK_IF && kind != CK_ELSE) return fail(f, "then without if");
        f->ctrl_sp--;
        w->code[idx].val = w->code_len;
        return 0;
    }
    if (strcmp(tok, "begin") == 0) {
        push_ctrl(f, CK_BEGIN, w->code_len);
        return 0;
    }
    if (strcmp(tok, "until") == 0) {
        if (f->ctrl_sp <= 0 || f->ctrl_kind[f->ctrl_sp - 1] != CK_BEGIN)
            return fail(f, "until without begin");
        int idx = f->ctrl_idx[--f->ctrl_sp];
        return emit_instr(f, OP_ZBRANCH, idx);
    }
    if (strcmp(tok, "again") == 0) {
        if (f->ctrl_sp <= 0 || f->ctrl_kind[f->ctrl_sp - 1] != CK_BEGIN)
            return fail(f, "again without begin");
        int idx = f->ctrl_idx[--f->ctrl_sp];
        return emit_instr(f, OP_BRANCH, idx);
    }
    if (strcmp(tok, "while") == 0) {
        if (f->ctrl_sp <= 0 || f->ctrl_kind[f->ctrl_sp - 1] != CK_BEGIN)
            return fail(f, "while without begin");
        int idx = w->code_len;
        if (emit_instr(f, OP_ZBRANCH, 0) != 0) return -1;
        push_ctrl(f, CK_WHILE, idx);
        return 0;
    }
    if (strcmp(tok, "repeat") == 0) {
        if (f->ctrl_sp < 2 || f->ctrl_kind[f->ctrl_sp - 1] != CK_WHILE ||
            f->ctrl_kind[f->ctrl_sp - 2] != CK_BEGIN)
            return fail(f, "repeat without while");
        int while_idx = f->ctrl_idx[--f->ctrl_sp];
        int begin_idx = f->ctrl_idx[--f->ctrl_sp];
        if (emit_instr(f, OP_BRANCH, begin_idx) != 0) return -1;
        w->code[while_idx].val = w->code_len;
        return 0;
    }
    return 1; // not a control word
}

static bool is_control_word(const char *tok)
{
    return strcmp(tok, "if") == 0 || strcmp(tok, "else") == 0 ||
           strcmp(tok, "then") == 0 || strcmp(tok, "begin") == 0 ||
           strcmp(tok, "until") == 0 || strcmp(tok, "again") == 0 ||
           strcmp(tok, "while") == 0 || strcmp(tok, "repeat") == 0;
}

int forth_eval(forth_t *f, const char *src)
{
    if (f == NULL || src == NULL)
        return -1;
    f->err = 0;
    f->errmsg[0] = 0;
    tok_t t;
    t.p = src;
    char tok[64];
    while (next_token(&t, tok, sizeof(tok)) > 0) {
        if (strcmp(tok, "\\") == 0)
            continue;
        if (strcmp(tok, ".\"") == 0) {
            const char *p = t.p;
            if (*p == ' ')
                p++;
            const char *start = p;
            while (*p != 0 && *p != '"')
                p++;
            if (*p != '"') {
                fail(f, "unterminated string");
                goto err_out;
            }
            int slen = (int)(p - start);
            t.p = p + 1;
            if (f->compiling) {
                int sid = add_forth_string(f, start, slen);
                if (sid < 0) {
                    fail(f, "string pool full");
                    goto err_out;
                }
                if (emit_instr(f, OP_PRINTSTR, sid) != 0)
                    goto err_out;
            } else {
                for (int i = 0; i < slen; i++)
                    out_char(f, start[i]);
            }
            continue;
        }

        if (f->compiling) {
            if (strcmp(tok, ";") == 0) {
                if (f->ctrl_sp != 0) {
                    fail(f, "unmatched control structure");
                    goto err_out;
                }
                f->compiling = 0;
                f->cur_def = -1;
                continue;
            }
            if (is_control_word(tok)) {
                if (compile_control(f, tok) != 0) goto err_out;
                continue;
            }
            int64_t num = 0;
            if (parse_number(tok, &num)) {
                if (emit_instr(f, OP_LIT, num) != 0) goto err_out;
                continue;
            }
            int wi = find_word(f, tok);
            if (wi < 0) {
                fail(f, "undefined word");
                goto err_out;
            }
            if (emit_instr(f, wi, 0) != 0) goto err_out;
            continue;
        }

        // interpreting state
        if (strcmp(tok, ":") == 0) {
            char name[64];
            if (next_token(&t, name, sizeof(name)) <= 0) {
                fail(f, "missing definition name");
                goto err_out;
            }
            if (find_word(f, name) >= 0) {
                fail(f, "word already defined");
                goto err_out;
            }
            int wi = add_word(f, name, WK_COLON);
            if (wi < 0) goto err_out;
            f->cur_def = wi;
            f->compiling = 1;
            f->ctrl_sp = 0;
            continue;
        }
        if (strcmp(tok, "variable") == 0) {
            char name[64];
            if (next_token(&t, name, sizeof(name)) <= 0) {
                fail(f, "missing variable name");
                goto err_out;
            }
            if (f->here >= DATA_CELLS) {
                fail(f, "data space full");
                goto err_out;
            }
            int wi = add_word(f, name, WK_VARIABLE);
            if (wi < 0) goto err_out;
            f->words[wi].addr = f->here;
            f->data[f->here++] = 0;
            continue;
        }
        if (strcmp(tok, "create") == 0) {
            char name[64];
            if (next_token(&t, name, sizeof(name)) <= 0) {
                fail(f, "missing create name");
                goto err_out;
            }
            if (f->here >= DATA_CELLS) {
                fail(f, "data space full");
                goto err_out;
            }
            int wi = add_word(f, name, WK_VARIABLE);
            if (wi < 0) goto err_out;
            f->words[wi].addr = f->here; // data field starts at HERE; ,/allot populate it
            continue;
        }
        if (strcmp(tok, "constant") == 0) {
            char name[64];
            if (next_token(&t, name, sizeof(name)) <= 0) {
                fail(f, "missing constant name");
                goto err_out;
            }
            int64_t v;
            if (pop(f, &v)) goto err_out;
            int wi = add_word(f, name, WK_CONSTANT);
            if (wi < 0) goto err_out;
            f->words[wi].value = v;
            continue;
        }
        if (strcmp(tok, ";") == 0 || is_control_word(tok)) {
            fail(f, "compile-only word outside definition");
            goto err_out;
        }

        int64_t num = 0;
        if (parse_number(tok, &num)) {
            if (push(f, num) != 0) goto err_out;
            continue;
        }
        int wi = find_word(f, tok);
        if (wi < 0) {
            fail(f, "undefined word");
            goto err_out;
        }
        if (exec_word(f, wi, 0) != 0) goto err_out;
    }
    if (f->compiling) {
        fail(f, "unterminated definition");
        goto err_out;
    }
    return 0;

err_out:
    f->compiling = 0;
    f->cur_def = -1;
    f->ctrl_sp = 0;
    return -1;
}

// ---- builtin table / lifecycle --------------------------------------------

static const struct {
    const char *name;
    int (*fn)(forth_t *);
} builtins[] = {
    {"dup", bi_dup}, {"drop", bi_drop}, {"swap", bi_swap}, {"over", bi_over},
    {"rot", bi_rot}, {"-rot", bi_mrot}, {"nip", bi_nip}, {"tuck", bi_tuck},
    {"2dup", bi_2dup}, {"2drop", bi_2drop}, {"2swap", bi_2swap}, {"pick", bi_pick},
    {"?dup", bi_qdup}, {"depth", bi_depth},
    {"+", bi_add}, {"-", bi_sub}, {"*", bi_mul}, {"/", bi_div},
    {"mod", bi_mod}, {"/mod", bi_divmod}, {"negate", bi_negate},
    {"abs", bi_abs}, {"1+", bi_inc}, {"1-", bi_dec}, {"min", bi_min},
    {"max", bi_max},
    {"=", bi_eq}, {"<>", bi_ne}, {"<", bi_lt}, {">", bi_gt},
    {"<=", bi_le}, {">=", bi_ge}, {"0=", bi_zeq}, {"0<", bi_zlt},
    {"0>", bi_zgt}, {"not", bi_zeq},
    {"and", bi_and}, {"or", bi_or}, {"xor", bi_xor}, {"invert", bi_invert},
    {"lshift", bi_lshift}, {"rshift", bi_rshift},
    {"@", bi_fetch}, {"!", bi_store}, {"+!", bi_addstore},
    {"c@", bi_cfetch}, {"c!", bi_cstore},
    {"emit", bi_emit}, {".", bi_dot}, {".s", bi_dots}, {"cr", bi_cr},
    {"space", bi_space},
    {">r", bi_tor}, {"r>", bi_fromr}, {"r@", bi_rfetch},
    {"here", bi_here}, {",", bi_comma}, {"allot", bi_allot}, {"words", bi_words},
};

forth_t *forth_create(void)
{
    forth_t *f = (forth_t *)malloc(sizeof(forth_t));
    if (f == NULL)
        return NULL;
    memset(f, 0, sizeof(*f));
    f->out[0] = 0;
    for (unsigned i = 0; i < sizeof(builtins) / sizeof(builtins[0]); i++) {
        int wi = add_word(f, builtins[i].name, WK_BUILTIN);
        if (wi < 0) {
            forth_destroy(f);
            return NULL;
        }
        f->words[wi].fn = builtins[i].fn;
    }
    return f;
}

void forth_destroy(forth_t *f)
{
    if (f == NULL)
        return;
    for (int i = 0; i < f->nstrs; i++)
        free(f->strs[i]);
    free(f);
}

int forth_depth(forth_t *f) { return f != NULL ? f->sp : 0; }

int64_t forth_pop(forth_t *f)
{
    int64_t v = 0;
    if (f != NULL)
        pop(f, &v);
    return v;
}

const char *forth_output(forth_t *f, int *len)
{
    if (f == NULL) {
        if (len) *len = 0;
        return "";
    }
    if (len) *len = f->out_len;
    return f->out;
}

void forth_clear_output(forth_t *f)
{
    if (f != NULL) {
        f->out_len = 0;
        f->out[0] = 0;
    }
}

const char *forth_error(forth_t *f)
{
    if (f == NULL)
        return "null forth";
    return f->errmsg;
}
