// Copyright (c) 2026 Himanshu Goel
// MIT License
//
// TinyCC: a compact in-OS C-subset compiler that emits x86-64 ELF ET_EXEC
// images directly (no assembler, linker, or libc dependency). This is an
// experiment in a low-baggage self-hosting path: a few thousand lines of C
// instead of porting GCC/Clang.

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <types.h>

#include "tinycc.h"
#include <elf_types.h>

typedef struct arena_chunk {
    struct arena_chunk *next;
    size_t used;
    size_t cap;
    uint8_t data[0];
} arena_chunk_t;

typedef struct cc cc_t;

// ---------------------------------------------------------------------------
// Types
// ---------------------------------------------------------------------------

typedef enum {
    TY_VOID,
    TY_CHAR,
    TY_INT,
    TY_LONG,
    TY_PTR,
    TY_ARRAY,
} type_kind_t;

typedef struct type {
    type_kind_t kind;
    size_t size;
    size_t align;
    struct type *base;
    int array_len; // -1 = incomplete
} type_t;

static type_t ty_void_s = {TY_VOID, 0, 1, NULL, 0};
static type_t ty_char_s = {TY_CHAR, 1, 1, NULL, 0};
static type_t ty_int_s = {TY_INT, 4, 4, NULL, 0};
static type_t ty_long_s = {TY_LONG, 8, 8, NULL, 0};

// ---------------------------------------------------------------------------
// Tokens
// ---------------------------------------------------------------------------

typedef enum {
    TK_EOF,
    TK_IDENT,
    TK_NUM,
    TK_STR,
    TK_CHAR,
    TK_PUNCT,
} tok_kind_t;

typedef struct token {
    tok_kind_t kind;
    const char *start;
    int len;
    int64_t val;
    int line;
    char *str; // decoded string bytes (NUL terminated) for TK_STR
    int str_len;
} token_t;

// ---------------------------------------------------------------------------
// AST
// ---------------------------------------------------------------------------

typedef struct symbol symbol_t;
typedef struct node node_t;

typedef enum {
    ND_NUM,
    ND_VAR,
    ND_STR,
    ND_ADD,
    ND_SUB,
    ND_MUL,
    ND_DIV,
    ND_MOD,
    ND_EQ,
    ND_NE,
    ND_LT,
    ND_LE,
    ND_GT,
    ND_GE,
    ND_LOGAND,
    ND_LOGOR,
    ND_BITAND,
    ND_BITOR,
    ND_BITXOR,
    ND_SHL,
    ND_SHR,
    ND_NEG,
    ND_NOT,
    ND_BITNOT,
    ND_ADDR,
    ND_DEREF,
    ND_ASSIGN,
    ND_CAST,
    ND_CALL,
    ND_COND,
    ND_PREINC,
    ND_PREDEC,
    ND_POSTINC,
    ND_POSTDEC,
    ND_COMMA,
    ND_BLOCK,
    ND_EXPR_STMT,
    ND_IF,
    ND_WHILE,
    ND_FOR,
    ND_RETURN,
    ND_BREAK,
    ND_CONTINUE,
    ND_VARDECL,
    ND_NULL_STMT,
} node_kind_t;

struct node {
    node_kind_t kind;
    type_t *ty;
    int line;

    int64_t ival;
    int str_id;
    int op; // assignment/compound op token

    symbol_t *sym;
    node_t *lhs;
    node_t *rhs;
    node_t *cond;
    node_t *then_b;
    node_t *else_b;
    node_t *init;
    node_t *inc;
    node_t *body;
    node_t *next;

    node_t **args;
    int nargs;
};

struct symbol {
    char *name;
    type_t *ty;
    bool is_local;
    bool is_func;
    bool defined;
    int offset;      // local: positive distance below rbp
    int gid;         // index into globals[] (for globals)
    int fid;         // index into funcs[] (for functions)
    int data_off;    // global data offset
    int init_kind;   // 0 none, 1 const, 2 string addr, 3 string bytes
    int64_t init_val;
    int init_str;
    struct symbol *next;
};

typedef struct strlit {
    char *data;
    int len;
    int off;
} strlit_t;

typedef struct func {
    symbol_t *sym;
    node_t *body;
    int nparams;
    symbol_t *params[6];
    int frame_size;
    int code_off;
    bool defined;
} func_t;

typedef struct scope {
    symbol_t *syms;
    struct scope *parent;
} scope_t;

typedef struct fixup {
    int kind; // 0 label, 1 call, 2 global addr, 3 string addr
    size_t off;
    int id;
} fixup_t;

typedef struct dfix {
    int off;
    int kind; // 2 global addr, 3 string addr
    int id;
} dfix_t;

struct cc {
    const char *src;
    size_t src_len;

    arena_chunk_t *arena;

    token_t *toks;
    int ntoks;
    int tok_cap;
    int pos;

    bool err;
    int err_line;
    char err_msg[128];

    uint8_t *code;
    size_t code_len;
    size_t code_cap;

    int *label_pos;
    int nlabels;
    int label_cap;

    symbol_t **globals;
    int nglobals;
    int global_cap;

    func_t *funcs;
    int nfuncs;
    int func_cap;

    strlit_t *strings;
    int nstrings;
    int string_cap;

    fixup_t *fixups;
    int nfixups;
    int fixup_cap;

    dfix_t *dfixes;
    int ndfixes;
    int dfix_cap;

    scope_t *scope;
    int local_offset;
    int cur_func;
    uint64_t text_base;

    // codegen state
    int epilogue_label;
    int break_labels[64];
    int cont_labels[64];
    int break_sp;
    int cont_sp;

    tinycc_result_t *out;
};

// ---------------------------------------------------------------------------
// Arena / buffer helpers
// ---------------------------------------------------------------------------

static void *arena_alloc(cc_t *cc, size_t n)
{
    n = (n + 7u) & ~(size_t)7u;
    if (n == 0)
        n = 8;
    arena_chunk_t *c = cc->arena;
    if (c == NULL || c->cap - c->used < n) {
        size_t cap = 65536;
        if (cap < n)
            cap = n;
        arena_chunk_t *nc = (arena_chunk_t *)malloc(sizeof(arena_chunk_t) + cap);
        if (nc == NULL) {
            if (!cc->err) {
                cc->err = true;
                cc->err_msg[0] = 0;
                memcpy(cc->err_msg, "out of memory", 14);
            }
            return NULL;
        }
        nc->next = cc->arena;
        nc->used = 0;
        nc->cap = cap;
        cc->arena = nc;
        c = nc;
    }
    void *p = c->data + c->used;
    c->used += n;
    memset(p, 0, n);
    return p;
}

static char *arena_strndup(cc_t *cc, const char *s, int len)
{
    char *p = (char *)arena_alloc(cc, (size_t)len + 1);
    if (p == NULL)
        return NULL;
    for (int i = 0; i < len; i++)
        p[i] = s[i];
    p[len] = 0;
    return p;
}

static void cc_error(cc_t *cc, int line, const char *msg)
{
    if (cc->err)
        return;
    cc->err = true;
    cc->err_line = line;
    int i = 0;
    if (msg != NULL) {
        while (msg[i] != 0 && i < 127) {
            cc->err_msg[i] = msg[i];
            i++;
        }
    }
    cc->err_msg[i] = 0;
}

static void arena_free(cc_t *cc)
{
    arena_chunk_t *c = cc->arena;
    while (c != NULL) {
        arena_chunk_t *n = c->next;
        free(c);
        c = n;
    }
    cc->arena = NULL;
}

static type_t *new_type(cc_t *cc, type_kind_t kind, size_t size, size_t align,
                        type_t *base, int array_len)
{
    type_t *t = (type_t *)arena_alloc(cc, sizeof(type_t));
    if (t == NULL)
        return NULL;
    t->kind = kind;
    t->size = size;
    t->align = align;
    t->base = base;
    t->array_len = array_len;
    return t;
}

static type_t *ptr_to(cc_t *cc, type_t *base)
{
    return new_type(cc, TY_PTR, 8, 8, base, 0);
}

static type_t *array_of(cc_t *cc, type_t *base, int len)
{
    size_t sz = (len < 0) ? 0 : base->size * (size_t)len;
    return new_type(cc, TY_ARRAY, sz, base->align, base, len);
}

static type_t *decay_type(cc_t *cc, type_t *t)
{
    if (t != NULL && t->kind == TY_ARRAY)
        return ptr_to(cc, t->base);
    return t;
}

static bool is_ptrish(type_t *t)
{
    return t != NULL && (t->kind == TY_PTR || t->kind == TY_ARRAY);
}

static bool is_intish(type_t *t)
{
    return t != NULL && (t->kind == TY_CHAR || t->kind == TY_INT || t->kind == TY_LONG);
}

static size_t align_up(size_t v, size_t a)
{
    if (a == 0)
        a = 1;
    return (v + a - 1) & ~(a - 1);
}

// ---------------------------------------------------------------------------
// Lexer
// ---------------------------------------------------------------------------

static void tok_push(cc_t *cc, token_t t)
{
    if (cc->ntoks >= cc->tok_cap) {
        int ncap = cc->tok_cap ? cc->tok_cap * 2 : 256;
        token_t *nt = (token_t *)realloc(cc->toks, (size_t)ncap * sizeof(token_t));
        if (nt == NULL) {
            cc_error(cc, t.line, "out of memory");
            return;
        }
        cc->toks = nt;
        cc->tok_cap = ncap;
    }
    cc->toks[cc->ntoks++] = t;
}

static int is_ident_start(int c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

static int is_ident_char(int c)
{
    return is_ident_start(c) || (c >= '0' && c <= '9');
}

static int is_digit(int c) { return c >= '0' && c <= '9'; }

static int hex_val(int c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

static int lex_escape(const char **pp)
{
    const char *p = *pp;
    int c = (unsigned char)*p++;
    int out = c;
    if (c == 'n') out = '\n';
    else if (c == 't') out = '\t';
    else if (c == 'r') out = '\r';
    else if (c == '0') out = 0;
    else if (c == '\\') out = '\\';
    else if (c == '\'') out = '\'';
    else if (c == '"') out = '"';
    else if (c == 'x') {
        int v = 0, n = 0;
        while (hex_val((unsigned char)*p) >= 0 && n < 2) {
            v = v * 16 + hex_val((unsigned char)*p);
            p++;
            n++;
        }
        out = v;
    }
    *pp = p;
    return out;
}

static int lex_source(cc_t *cc)
{
    const char *p = cc->src;
    const char *end = cc->src + cc->src_len;
    int line = 1;
    static const char *puncts[] = {
        "<<=", ">>=", "==", "!=", "<=", ">=", "&&", "||", "<<", ">>",
        "++", "--", "+=", "-=", "*=", "/=", "%=", "&=", "|=", "^=",
        "(", ")", "{", "}", "[", "]", ";", ",", "+", "-", "*", "/", "%",
        "&", "|", "^", "~", "!", "<", ">", "=", "?", ":", ".", NULL
    };

    while (p < end) {
        char c = *p;
        if (c == '\n') { line++; p++; continue; }
        if (c == ' ' || c == '\t' || c == '\r' || c == '\f' || c == '\v') { p++; continue; }
        if (c == '/' && p + 1 < end && p[1] == '/') {
            p += 2;
            while (p < end && *p != '\n') p++;
            continue;
        }
        if (c == '/' && p + 1 < end && p[1] == '*') {
            p += 2;
            bool closed = false;
            while (p + 1 < end) {
                if (p[0] == '*' && p[1] == '/') { p += 2; closed = true; break; }
                if (*p == '\n') line++;
                p++;
            }
            if (!closed) {
                cc_error(cc, line, "unterminated block comment");
                return -1;
            }
            continue;
        }

        token_t t;
        memset(&t, 0, sizeof(t));
        t.line = line;
        t.start = p;

        if (is_ident_start((unsigned char)c)) {
            const char *s = p;
            while (p < end && is_ident_char((unsigned char)*p)) p++;
            t.kind = TK_IDENT;
            t.start = s;
            t.len = (int)(p - s);
            tok_push(cc, t);
            continue;
        }

        if (is_digit((unsigned char)c)) {
            uint64_t v = 0;
            const char *s = p;
            if (c == '0' && p + 1 < end && (p[1] == 'x' || p[1] == 'X')) {
                p += 2;
                int digits = 0;
                while (p < end && hex_val((unsigned char)*p) >= 0) {
                    v = v * 16 + (uint64_t)hex_val((unsigned char)*p);
                    p++;
                    digits++;
                }
                if (digits == 0) {
                    cc_error(cc, line, "bad hex literal");
                    return -1;
                }
            } else {
                while (p < end && is_digit((unsigned char)*p)) {
                    v = v * 10 + (uint64_t)(*p - '0');
                    p++;
                }
            }
            while (p < end && (*p == 'L' || *p == 'l' || *p == 'U' || *p == 'u'))
                p++;
            t.kind = TK_NUM;
            t.start = s;
            t.len = (int)(p - s);
            t.val = (int64_t)v;
            tok_push(cc, t);
            continue;
        }

        if (c == '\'') {
            p++;
            if (p >= end) {
                cc_error(cc, line, "unterminated char literal");
                return -1;
            }
            int v;
            if (*p == '\\') {
                p++;
                v = lex_escape(&p);
            } else {
                v = (unsigned char)*p++;
            }
            if (p >= end || *p != '\'') {
                cc_error(cc, line, "bad char literal");
                return -1;
            }
            p++;
            t.kind = TK_CHAR;
            t.val = v;
            tok_push(cc, t);
            continue;
        }

        if (c == '"') {
            p++;
            // First pass to find the end; decode into arena scratch.
            const char *q = p;
            int maxlen = 0;
            while (q < end && *q != '"') {
                if (*q == '\\' && q + 1 < end)
                    q += 2;
                else
                    q++;
                maxlen++;
            }
            if (q >= end) {
                cc_error(cc, line, "unterminated string literal");
                return -1;
            }
            char *buf = (char *)arena_alloc(cc, (size_t)maxlen + 1);
            if (buf == NULL)
                return -1;
            int len = 0;
            while (p < end && *p != '"') {
                if (*p == '\\') {
                    p++;
                    buf[len++] = (char)lex_escape(&p);
                } else {
                    if (*p == '\n') line++;
                    buf[len++] = *p++;
                }
            }
            p++; // closing quote
            buf[len] = 0;
            t.kind = TK_STR;
            t.str = buf;
            t.str_len = len;
            tok_push(cc, t);
            continue;
        }

        // Punctuators, longest match first.
        bool matched = false;
        for (int i = 0; puncts[i] != NULL; i++) {
            int plen = (int)strlen(puncts[i]);
            if ((size_t)plen <= (size_t)(end - p)) {
                bool same = true;
                for (int j = 0; j < plen; j++) {
                    if (p[j] != puncts[i][j]) { same = false; break; }
                }
                if (same) {
                    t.kind = TK_PUNCT;
                    t.start = p;
                    t.len = plen;
                    tok_push(cc, t);
                    p += plen;
                    matched = true;
                    break;
                }
            }
        }
        if (matched)
            continue;

        cc_error(cc, line, "unexpected character");
        return -1;
    }

    token_t eof;
    memset(&eof, 0, sizeof(eof));
    eof.kind = TK_EOF;
    eof.line = line;
    tok_push(cc, eof);
    return 0;
}

static token_t *peek(cc_t *cc)
{
    if (cc->pos >= cc->ntoks)
        return &cc->toks[cc->ntoks - 1];
    return &cc->toks[cc->pos];
}

static token_t *peek_n(cc_t *cc, int n)
{
    int i = cc->pos + n;
    if (i >= cc->ntoks)
        i = cc->ntoks - 1;
    return &cc->toks[i];
}

static token_t *advance(cc_t *cc)
{
    token_t *t = peek(cc);
    if (cc->pos < cc->ntoks - 1)
        cc->pos++;
    return t;
}

static bool tok_text_is(token_t *t, const char *s)
{
    int n = (int)strlen(s);
    if (t->len != n)
        return false;
    for (int i = 0; i < n; i++)
        if (t->start[i] != s[i])
            return false;
    return true;
}

static bool is_punct(cc_t *cc, const char *s)
{
    token_t *t = peek(cc);
    return t->kind == TK_PUNCT && tok_text_is(t, s);
}

static bool is_kw(cc_t *cc, const char *s)
{
    token_t *t = peek(cc);
    return t->kind == TK_IDENT && tok_text_is(t, s);
}

static bool consume_punct(cc_t *cc, const char *s)
{
    if (is_punct(cc, s)) {
        advance(cc);
        return true;
    }
    return false;
}

static bool consume_kw(cc_t *cc, const char *s)
{
    if (is_kw(cc, s)) {
        advance(cc);
        return true;
    }
    return false;
}

static bool expect_punct(cc_t *cc, const char *s)
{
    if (!consume_punct(cc, s)) {
        cc_error(cc, peek(cc)->line, "expected punctuator");
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Parser helpers
// ---------------------------------------------------------------------------

enum {
    OP_NONE = 0,
    OP_ADD,
    OP_SUB,
    OP_MUL,
    OP_DIV,
    OP_MOD,
    OP_AND,
    OP_OR,
    OP_XOR,
    OP_SHL,
    OP_SHR,
};

static node_t *new_node(cc_t *cc, node_kind_t kind, int line)
{
    node_t *n = (node_t *)arena_alloc(cc, sizeof(node_t));
    if (n == NULL)
        return NULL;
    n->kind = kind;
    n->line = line;
    return n;
}

static node_t *new_num(cc_t *cc, int64_t v, int line)
{
    node_t *n = new_node(cc, ND_NUM, line);
    if (n == NULL)
        return NULL;
    n->ival = v;
    n->ty = &ty_long_s;
    return n;
}

static bool is_type_start(cc_t *cc)
{
    return is_kw(cc, "int") || is_kw(cc, "long") || is_kw(cc, "char") || is_kw(cc, "void");
}

static type_t *parse_type(cc_t *cc)
{
    type_t *t = NULL;
    if (consume_kw(cc, "int")) t = &ty_int_s;
    else if (consume_kw(cc, "long")) t = &ty_long_s;
    else if (consume_kw(cc, "char")) t = &ty_char_s;
    else if (consume_kw(cc, "void")) t = &ty_void_s;
    else {
        cc_error(cc, peek(cc)->line, "expected type");
        return NULL;
    }
    while (consume_punct(cc, "*"))
        t = ptr_to(cc, t);
    return t;
}

static type_t *parse_stars(cc_t *cc, type_t *base)
{
    type_t *t = base;
    while (consume_punct(cc, "*"))
        t = ptr_to(cc, t);
    return t;
}

static symbol_t *find_global(cc_t *cc, const char *name)
{
    for (int i = 0; i < cc->nglobals; i++) {
        if (strcmp(cc->globals[i]->name, name) == 0)
            return cc->globals[i];
    }
    return NULL;
}

static symbol_t *find_local(cc_t *cc, const char *name)
{
    for (scope_t *s = cc->scope; s != NULL; s = s->parent) {
        for (symbol_t *sym = s->syms; sym != NULL; sym = sym->next) {
            if (strcmp(sym->name, name) == 0)
                return sym;
        }
    }
    return NULL;
}

static symbol_t *lookup_symbol(cc_t *cc, const char *name)
{
    symbol_t *l = find_local(cc, name);
    if (l != NULL)
        return l;
    return find_global(cc, name);
}

static void push_scope(cc_t *cc)
{
    scope_t *s = (scope_t *)arena_alloc(cc, sizeof(scope_t));
    if (s == NULL)
        return;
    s->parent = cc->scope;
    s->syms = NULL;
    cc->scope = s;
}

static void pop_scope(cc_t *cc)
{
    if (cc->scope != NULL)
        cc->scope = cc->scope->parent;
}

static symbol_t *declare_local(cc_t *cc, const char *name, type_t *ty, int line)
{
    if (ty == NULL)
        return NULL;
    symbol_t *sym = (symbol_t *)arena_alloc(cc, sizeof(symbol_t));
    if (sym == NULL)
        return NULL;
    sym->name = arena_strndup(cc, name, (int)strlen(name));
    sym->ty = ty;
    sym->is_local = true;
    sym->gid = -1;
    sym->fid = -1;
    size_t slot = align_up(ty->size, 8);
    if (slot < 8)
        slot = 8;
    cc->local_offset += (int)slot;
    sym->offset = cc->local_offset;
    sym->next = cc->scope ? cc->scope->syms : NULL;
    if (cc->scope != NULL)
        cc->scope->syms = sym;
    (void)line;
    return sym;
}

static symbol_t *add_global(cc_t *cc, const char *name, type_t *ty, bool is_func, int line)
{
    symbol_t *sym = (symbol_t *)arena_alloc(cc, sizeof(symbol_t));
    if (sym == NULL)
        return NULL;
    sym->name = arena_strndup(cc, name, (int)strlen(name));
    sym->ty = ty;
    sym->is_local = false;
    sym->is_func = is_func;
    sym->gid = -1;
    sym->fid = -1;

    if (is_func) {
        if (cc->nfuncs >= cc->func_cap) {
            int ncap = cc->func_cap ? cc->func_cap * 2 : 16;
            func_t *nf = (func_t *)realloc(cc->funcs, (size_t)ncap * sizeof(func_t));
            if (nf == NULL) {
                cc_error(cc, line, "out of memory");
                return NULL;
            }
            cc->funcs = nf;
            cc->func_cap = ncap;
        }
        int fid = cc->nfuncs++;
        memset(&cc->funcs[fid], 0, sizeof(func_t));
        cc->funcs[fid].sym = sym;
        cc->funcs[fid].code_off = -1;
        sym->fid = fid;
    } else {
        if (cc->nglobals >= cc->global_cap) {
            int ncap = cc->global_cap ? cc->global_cap * 2 : 32;
            symbol_t **ng = (symbol_t **)realloc(cc->globals, (size_t)ncap * sizeof(symbol_t *));
            if (ng == NULL) {
                cc_error(cc, line, "out of memory");
                return NULL;
            }
            cc->globals = ng;
            cc->global_cap = ncap;
        }
        int gid = cc->nglobals++;
        cc->globals[gid] = sym;
        sym->gid = gid;
    }

    if (cc->nglobals >= cc->global_cap) {
        // The first global also needs to be in globals[] for data layout.
    }
    // For function symbols we keep a pointer in globals[] too, so forward
    // references by name resolve and data layout can skip functions.
    if (is_func) {
        // not placed in globals[]; find_global scans both lists
    }
    return sym;
}

static symbol_t *find_or_create_func(cc_t *cc, const char *name, int line)
{
    for (int i = 0; i < cc->nfuncs; i++) {
        if (strcmp(cc->funcs[i].sym->name, name) == 0)
            return cc->funcs[i].sym;
    }
    return add_global(cc, name, &ty_long_s, true, line);
}

static symbol_t *find_or_create_global(cc_t *cc, const char *name, int line)
{
    symbol_t *g = find_global(cc, name);
    if (g != NULL)
        return g;
    return add_global(cc, name, &ty_long_s, false, line);
}

// ---------------------------------------------------------------------------
// Expression parser
// ---------------------------------------------------------------------------

static int add_string(cc_t *cc, const char *s, int len)
{
    if (cc->nstrings >= cc->string_cap) {
        int ncap = cc->string_cap ? cc->string_cap * 2 : 16;
        strlit_t *ns = (strlit_t *)realloc(cc->strings, (size_t)ncap * sizeof(strlit_t));
        if (ns == NULL) {
            cc_error(cc, peek(cc)->line, "out of memory");
            return 0;
        }
        cc->strings = ns;
        cc->string_cap = ncap;
    }
    int id = cc->nstrings++;
    char *copy = (char *)arena_alloc(cc, (size_t)len + 1);
    if (copy == NULL)
        return 0;
    for (int i = 0; i < len; i++)
        copy[i] = s[i];
    copy[len] = 0;
    cc->strings[id].data = copy;
    cc->strings[id].len = len;
    cc->strings[id].off = -1;
    return id;
}

static node_t *new_binary(cc_t *cc, node_kind_t kind, node_t *lhs, node_t *rhs, int line)
{
    if (lhs == NULL || rhs == NULL)
        return NULL;
    node_t *n = new_node(cc, kind, line);
    if (n == NULL)
        return NULL;
    n->lhs = lhs;
    n->rhs = rhs;

    type_t *lt = lhs->ty;
    type_t *rt = rhs->ty;
    bool lp = is_ptrish(lt);
    bool rp = is_ptrish(rt);

    if (kind == ND_ADD) {
        if (lp && is_intish(rt))
            n->ty = decay_type(cc, lt);
        else if (rp && is_intish(lt))
            n->ty = decay_type(cc, rt);
        else if (is_intish(lt) && is_intish(rt))
            n->ty = &ty_long_s;
        else {
            cc_error(cc, line, "invalid operands to +");
            return NULL;
        }
    } else if (kind == ND_SUB) {
        if (lp && is_intish(rt))
            n->ty = decay_type(cc, lt);
        else if (lp && rp)
            n->ty = &ty_long_s;
        else if (is_intish(lt) && is_intish(rt))
            n->ty = &ty_long_s;
        else {
            cc_error(cc, line, "invalid operands to -");
            return NULL;
        }
    } else if (kind == ND_EQ || kind == ND_NE || kind == ND_LT ||
               kind == ND_LE || kind == ND_GT || kind == ND_GE ||
               kind == ND_LOGAND || kind == ND_LOGOR) {
        n->ty = &ty_int_s;
    } else {
        n->ty = &ty_long_s;
    }
    return n;
}

static bool is_lvalue(node_t *n)
{
    if (n == NULL)
        return false;
    if (n->kind == ND_VAR)
        return n->ty != NULL && n->ty->kind != TY_ARRAY;
    if (n->kind == ND_DEREF)
        return n->ty != NULL && n->ty->kind != TY_VOID;
    return false;
}

static node_t *parse_expr(cc_t *cc);
static node_t *parse_assign(cc_t *cc);
static node_t *parse_unary(cc_t *cc);

static node_t *parse_primary(cc_t *cc)
{
    token_t *t = peek(cc);
    int line = t->line;

    if (consume_punct(cc, "(")) {
        // Cast: '(' type ')' unary
        if (is_type_start(cc)) {
            type_t *ty = parse_type(cc);
            if (cc->err) return NULL;
            if (!expect_punct(cc, ")")) return NULL;
            node_t *op = parse_unary(cc);
            if (op == NULL) return NULL;
            node_t *n = new_node(cc, ND_CAST, line);
            if (n == NULL) return NULL;
            n->lhs = op;
            n->ty = ty;
            return n;
        }
        node_t *e = parse_expr(cc);
        if (e == NULL) return NULL;
        if (!expect_punct(cc, ")")) return NULL;
        return e;
    }

    if (t->kind == TK_NUM || t->kind == TK_CHAR) {
        advance(cc);
        return new_num(cc, t->val, line);
    }

    if (t->kind == TK_STR) {
        advance(cc);
        int id = add_string(cc, t->str, t->str_len);
        if (cc->err) return NULL;
        node_t *n = new_node(cc, ND_STR, line);
        if (n == NULL) return NULL;
        n->str_id = id;
        n->ty = ptr_to(cc, &ty_char_s);
        return n;
    }

    if (is_kw(cc, "sizeof")) {
        advance(cc);
        if (consume_punct(cc, "(")) {
            if (is_type_start(cc)) {
                type_t *ty = parse_type(cc);
                if (cc->err) return NULL;
                if (!expect_punct(cc, ")")) return NULL;
                return new_num(cc, (int64_t)(ty ? ty->size : 0), line);
            }
            node_t *e = parse_expr(cc);
            if (e == NULL) return NULL;
            if (!expect_punct(cc, ")")) return NULL;
            return new_num(cc, (int64_t)(e->ty ? e->ty->size : 0), line);
        }
        node_t *e = parse_unary(cc);
        if (e == NULL) return NULL;
        return new_num(cc, (int64_t)(e->ty ? e->ty->size : 0), line);
    }

    if (t->kind == TK_IDENT) {
        char name[128];
        int nlen = t->len < 127 ? t->len : 127;
        for (int i = 0; i < nlen; i++)
            name[i] = t->start[i];
        name[nlen] = 0;
        advance(cc);

        if (consume_punct(cc, "(")) {
            symbol_t *fsym = find_or_create_func(cc, name, line);
            if (fsym == NULL) return NULL;
            node_t *n = new_node(cc, ND_CALL, line);
            if (n == NULL) return NULL;
            n->sym = fsym;
            n->ty = fsym->ty ? fsym->ty : &ty_long_s;

            node_t *args[6];
            int nargs = 0;
            if (!consume_punct(cc, ")")) {
                for (;;) {
                    node_t *a = parse_assign(cc);
                    if (a == NULL) return NULL;
                    if (nargs >= 6) {
                        cc_error(cc, line, "too many arguments (max 6)");
                        return NULL;
                    }
                    args[nargs++] = a;
                    if (consume_punct(cc, ")"))
                        break;
                    if (!expect_punct(cc, ","))
                        return NULL;
                }
            }
            if (nargs > 0) {
                n->args = (node_t **)arena_alloc(cc, (size_t)nargs * sizeof(node_t *));
                if (n->args == NULL) return NULL;
                for (int i = 0; i < nargs; i++)
                    n->args[i] = args[i];
            }
            n->nargs = nargs;
            return n;
        }

        symbol_t *sym = lookup_symbol(cc, name);
        if (sym == NULL)
            sym = find_or_create_global(cc, name, line);
        if (sym == NULL) return NULL;
        node_t *n = new_node(cc, ND_VAR, line);
        if (n == NULL) return NULL;
        n->sym = sym;
        n->ty = sym->ty;
        return n;
    }

    cc_error(cc, line, "expected expression");
    return NULL;
}

static node_t *parse_postfix(cc_t *cc)
{
    node_t *e = parse_primary(cc);
    if (e == NULL)
        return NULL;
    for (;;) {
        if (is_punct(cc, "[")) {
            int line = peek(cc)->line;
            advance(cc);
            node_t *idx = parse_expr(cc);
            if (idx == NULL) return NULL;
            if (!expect_punct(cc, "]")) return NULL;
            node_t *add = new_binary(cc, ND_ADD, e, idx, line);
            if (add == NULL) return NULL;
            if (!is_ptrish(add->ty)) {
                cc_error(cc, line, "subscripted value is not a pointer/array");
                return NULL;
            }
            type_t *base = decay_type(cc, add->ty)->base;
            node_t *d = new_node(cc, ND_DEREF, line);
            if (d == NULL) return NULL;
            d->lhs = add;
            d->ty = base;
            e = d;
        } else if (is_punct(cc, "++") || is_punct(cc, "--")) {
            bool inc = is_punct(cc, "++");
            int line = peek(cc)->line;
            advance(cc);
            if (!is_lvalue(e)) {
                cc_error(cc, line, "operand of ++/-- is not an lvalue");
                return NULL;
            }
            node_t *n = new_node(cc, inc ? ND_POSTINC : ND_POSTDEC, line);
            if (n == NULL) return NULL;
            n->lhs = e;
            n->ty = e->ty;
            e = n;
        } else {
            break;
        }
    }
    return e;
}

static node_t *parse_unary(cc_t *cc)
{
    int line = peek(cc)->line;
    if (consume_punct(cc, "-")) {
        node_t *op = parse_unary(cc);
        if (op == NULL) return NULL;
        node_t *n = new_node(cc, ND_NEG, line);
        n->lhs = op;
        n->ty = &ty_long_s;
        return n;
    }
    if (consume_punct(cc, "+"))
        return parse_unary(cc);
    if (consume_punct(cc, "!")) {
        node_t *op = parse_unary(cc);
        if (op == NULL) return NULL;
        node_t *n = new_node(cc, ND_NOT, line);
        n->lhs = op;
        n->ty = &ty_int_s;
        return n;
    }
    if (consume_punct(cc, "~")) {
        node_t *op = parse_unary(cc);
        if (op == NULL) return NULL;
        node_t *n = new_node(cc, ND_BITNOT, line);
        n->lhs = op;
        n->ty = &ty_long_s;
        return n;
    }
    if (consume_punct(cc, "*")) {
        node_t *op = parse_unary(cc);
        if (op == NULL) return NULL;
        if (!is_ptrish(op->ty)) {
            cc_error(cc, line, "dereference of non-pointer");
            return NULL;
        }
        node_t *n = new_node(cc, ND_DEREF, line);
        n->lhs = op;
        n->ty = decay_type(cc, op->ty)->base;
        return n;
    }
    if (consume_punct(cc, "&")) {
        node_t *op = parse_unary(cc);
        if (op == NULL) return NULL;
        if (!is_lvalue(op) && !(op->kind == ND_VAR && op->ty && op->ty->kind == TY_ARRAY)) {
            cc_error(cc, line, "address-of requires an lvalue");
            return NULL;
        }
        node_t *n = new_node(cc, ND_ADDR, line);
        n->lhs = op;
        n->ty = ptr_to(cc, op->ty);
        return n;
    }
    if (is_punct(cc, "++") || is_punct(cc, "--")) {
        bool inc = is_punct(cc, "++");
        advance(cc);
        node_t *op = parse_unary(cc);
        if (op == NULL) return NULL;
        if (!is_lvalue(op)) {
            cc_error(cc, line, "operand of ++/-- is not an lvalue");
            return NULL;
        }
        node_t *n = new_node(cc, inc ? ND_PREINC : ND_PREDEC, line);
        n->lhs = op;
        n->ty = op->ty;
        return n;
    }
    return parse_postfix(cc);
}

static node_t *parse_mul(cc_t *cc)
{
    node_t *l = parse_unary(cc);
    if (l == NULL) return NULL;
    for (;;) {
        int line = peek(cc)->line;
        node_kind_t k;
        if (consume_punct(cc, "*")) k = ND_MUL;
        else if (consume_punct(cc, "/")) k = ND_DIV;
        else if (consume_punct(cc, "%")) k = ND_MOD;
        else break;
        node_t *r = parse_unary(cc);
        if (r == NULL) return NULL;
        l = new_binary(cc, k, l, r, line);
        if (l == NULL) return NULL;
    }
    return l;
}

static node_t *parse_add(cc_t *cc)
{
    node_t *l = parse_mul(cc);
    if (l == NULL) return NULL;
    for (;;) {
        int line = peek(cc)->line;
        node_kind_t k;
        if (consume_punct(cc, "+")) k = ND_ADD;
        else if (consume_punct(cc, "-")) k = ND_SUB;
        else break;
        node_t *r = parse_mul(cc);
        if (r == NULL) return NULL;
        l = new_binary(cc, k, l, r, line);
        if (l == NULL) return NULL;
    }
    return l;
}

static node_t *parse_shift(cc_t *cc)
{
    node_t *l = parse_add(cc);
    if (l == NULL) return NULL;
    for (;;) {
        int line = peek(cc)->line;
        node_kind_t k;
        if (consume_punct(cc, "<<")) k = ND_SHL;
        else if (consume_punct(cc, ">>")) k = ND_SHR;
        else break;
        node_t *r = parse_add(cc);
        if (r == NULL) return NULL;
        l = new_binary(cc, k, l, r, line);
        if (l == NULL) return NULL;
    }
    return l;
}

static node_t *parse_rel(cc_t *cc)
{
    node_t *l = parse_shift(cc);
    if (l == NULL) return NULL;
    for (;;) {
        int line = peek(cc)->line;
        node_kind_t k;
        if (consume_punct(cc, "<")) k = ND_LT;
        else if (consume_punct(cc, "<=")) k = ND_LE;
        else if (consume_punct(cc, ">")) k = ND_GT;
        else if (consume_punct(cc, ">=")) k = ND_GE;
        else break;
        node_t *r = parse_shift(cc);
        if (r == NULL) return NULL;
        l = new_binary(cc, k, l, r, line);
        if (l == NULL) return NULL;
    }
    return l;
}

static node_t *parse_eq(cc_t *cc)
{
    node_t *l = parse_rel(cc);
    if (l == NULL) return NULL;
    for (;;) {
        int line = peek(cc)->line;
        node_kind_t k;
        if (consume_punct(cc, "==")) k = ND_EQ;
        else if (consume_punct(cc, "!=")) k = ND_NE;
        else break;
        node_t *r = parse_rel(cc);
        if (r == NULL) return NULL;
        l = new_binary(cc, k, l, r, line);
        if (l == NULL) return NULL;
    }
    return l;
}

static node_t *parse_bitand(cc_t *cc)
{
    node_t *l = parse_eq(cc);
    if (l == NULL) return NULL;
    while (is_punct(cc, "&")) {
        int line = peek(cc)->line;
        advance(cc);
        node_t *r = parse_eq(cc);
        if (r == NULL) return NULL;
        l = new_binary(cc, ND_BITAND, l, r, line);
        if (l == NULL) return NULL;
    }
    return l;
}

static node_t *parse_bitxor(cc_t *cc)
{
    node_t *l = parse_bitand(cc);
    if (l == NULL) return NULL;
    while (is_punct(cc, "^")) {
        int line = peek(cc)->line;
        advance(cc);
        node_t *r = parse_bitand(cc);
        if (r == NULL) return NULL;
        l = new_binary(cc, ND_BITXOR, l, r, line);
        if (l == NULL) return NULL;
    }
    return l;
}

static node_t *parse_bitor(cc_t *cc)
{
    node_t *l = parse_bitxor(cc);
    if (l == NULL) return NULL;
    while (is_punct(cc, "|")) {
        int line = peek(cc)->line;
        advance(cc);
        node_t *r = parse_bitxor(cc);
        if (r == NULL) return NULL;
        l = new_binary(cc, ND_BITOR, l, r, line);
        if (l == NULL) return NULL;
    }
    return l;
}

static node_t *parse_logand(cc_t *cc)
{
    node_t *l = parse_bitor(cc);
    if (l == NULL) return NULL;
    while (is_punct(cc, "&&")) {
        int line = peek(cc)->line;
        advance(cc);
        node_t *r = parse_bitor(cc);
        if (r == NULL) return NULL;
        l = new_binary(cc, ND_LOGAND, l, r, line);
        if (l == NULL) return NULL;
    }
    return l;
}

static node_t *parse_logor(cc_t *cc)
{
    node_t *l = parse_logand(cc);
    if (l == NULL) return NULL;
    while (is_punct(cc, "||")) {
        int line = peek(cc)->line;
        advance(cc);
        node_t *r = parse_logand(cc);
        if (r == NULL) return NULL;
        l = new_binary(cc, ND_LOGOR, l, r, line);
        if (l == NULL) return NULL;
    }
    return l;
}

static node_t *parse_cond(cc_t *cc)
{
    node_t *c = parse_logor(cc);
    if (c == NULL) return NULL;
    if (consume_punct(cc, "?")) {
        int line = peek(cc)->line;
        node_t *t = parse_expr(cc);
        if (t == NULL) return NULL;
        if (!expect_punct(cc, ":")) return NULL;
        node_t *e = parse_cond(cc);
        if (e == NULL) return NULL;
        node_t *n = new_node(cc, ND_COND, line);
        if (n == NULL) return NULL;
        n->cond = c;
        n->then_b = t;
        n->else_b = e;
        n->ty = (is_ptrish(t->ty) && is_ptrish(e->ty)) ? t->ty : &ty_long_s;
        return n;
    }
    return c;
}

static node_t *parse_assign(cc_t *cc)
{
    node_t *l = parse_cond(cc);
    if (l == NULL) return NULL;
    int line = peek(cc)->line;
    int op = OP_NONE;
    if (is_punct(cc, "=")) { advance(cc); op = OP_NONE; }
    else if (is_punct(cc, "+=")) { advance(cc); op = OP_ADD; }
    else if (is_punct(cc, "-=")) { advance(cc); op = OP_SUB; }
    else if (is_punct(cc, "*=")) { advance(cc); op = OP_MUL; }
    else if (is_punct(cc, "/=")) { advance(cc); op = OP_DIV; }
    else if (is_punct(cc, "%=")) { advance(cc); op = OP_MOD; }
    else if (is_punct(cc, "&=")) { advance(cc); op = OP_AND; }
    else if (is_punct(cc, "|=")) { advance(cc); op = OP_OR; }
    else if (is_punct(cc, "^=")) { advance(cc); op = OP_XOR; }
    else if (is_punct(cc, "<<=")) { advance(cc); op = OP_SHL; }
    else if (is_punct(cc, ">>=")) { advance(cc); op = OP_SHR; }
    else return l;

    if (!is_lvalue(l)) {
        cc_error(cc, line, "assignment target is not an lvalue");
        return NULL;
    }
    node_t *r = parse_assign(cc);
    if (r == NULL) return NULL;
    node_t *n = new_node(cc, ND_ASSIGN, line);
    if (n == NULL) return NULL;
    n->lhs = l;
    n->rhs = r;
    n->op = op;
    n->ty = l->ty;
    return n;
}

static node_t *parse_expr(cc_t *cc)
{
    node_t *l = parse_assign(cc);
    if (l == NULL) return NULL;
    while (consume_punct(cc, ",")) {
        int line = peek(cc)->line;
        node_t *r = parse_assign(cc);
        if (r == NULL) return NULL;
        node_t *n = new_node(cc, ND_COMMA, line);
        if (n == NULL) return NULL;
        n->lhs = l;
        n->rhs = r;
        n->ty = r->ty;
        l = n;
    }
    return l;
}

// ---------------------------------------------------------------------------
// Declarations, statements, top-level
// ---------------------------------------------------------------------------

static type_t *parse_base_type(cc_t *cc)
{
    if (consume_kw(cc, "int")) return &ty_int_s;
    if (consume_kw(cc, "long")) return &ty_long_s;
    if (consume_kw(cc, "char")) return &ty_char_s;
    if (consume_kw(cc, "void")) return &ty_void_s;
    cc_error(cc, peek(cc)->line, "expected type");
    return NULL;
}

// Parse: IDENT ( '[' [NUM] ']' )?
static type_t *parse_declarator(cc_t *cc, type_t *base, char *name_out, int name_cap, int line)
{
    token_t *t = peek(cc);
    if (t->kind != TK_IDENT) {
        cc_error(cc, line, "expected identifier");
        return NULL;
    }
    int nlen = t->len < (name_cap - 1) ? t->len : (name_cap - 1);
    for (int i = 0; i < nlen; i++)
        name_out[i] = t->start[i];
    name_out[nlen] = 0;
    advance(cc);

    type_t *ty = base;
    if (consume_punct(cc, "[")) {
        int len = -1;
        if (!consume_punct(cc, "]")) {
            token_t *nt = peek(cc);
            if (nt->kind != TK_NUM) {
                cc_error(cc, line, "array size must be a constant number");
                return NULL;
            }
            if (nt->val < 0 || nt->val > (1 << 20)) {
                cc_error(cc, line, "array size out of range");
                return NULL;
            }
            len = (int)nt->val;
            advance(cc);
            if (!expect_punct(cc, "]"))
                return NULL;
        }
        ty = array_of(cc, base, len);
    }
    return ty;
}

static node_t *parse_stmt(cc_t *cc);
static node_t *parse_block(cc_t *cc);

static node_t *parse_decl_stmt(cc_t *cc)
{
    int line = peek(cc)->line;
    type_t *base0 = parse_base_type(cc);
    if (cc->err) return NULL;

    node_t *head = NULL;
    node_t *tail = NULL;

    for (;;) {
        type_t *t = parse_stars(cc, base0);
        char name[128];
        type_t *ty = parse_declarator(cc, t, name, sizeof(name), peek(cc)->line);
        if (ty == NULL) return NULL;

        node_t *init = NULL;
        if (consume_punct(cc, "=")) {
            init = parse_assign(cc);
            if (init == NULL) return NULL;
        }

        if (ty->kind == TY_ARRAY && ty->array_len < 0) {
            if (init != NULL && init->kind == ND_STR && ty->base->kind == TY_CHAR) {
                int slen = cc->strings[init->str_id].len;
                ty->array_len = slen + 1;
                ty->size = (size_t)ty->array_len;
            } else {
                cc_error(cc, line, "incomplete array type needs string initializer");
                return NULL;
            }
        }

        symbol_t *sym = declare_local(cc, name, ty, line);
        if (sym == NULL) return NULL;

        if (init != NULL && init->kind == ND_STR && ty->kind == TY_ARRAY &&
            ty->base->kind == TY_CHAR) {
            // Emit zero-init of the array then element assignments.
            node_t *vd = new_node(cc, ND_VARDECL, line);
            if (vd == NULL) return NULL;
            vd->sym = sym;
            vd->ty = ty;
            vd->lhs = NULL;
            if (head == NULL) head = vd; else tail->next = vd;
            tail = vd;

            int slen = cc->strings[init->str_id].len;
            for (int i = 0; i <= slen; i++) {
                int ch = (i < slen) ? (unsigned char)cc->strings[init->str_id].data[i] : 0;
                node_t *var = new_node(cc, ND_VAR, line);
                var->sym = sym;
                var->ty = ty;
                node_t *idx = new_num(cc, i, line);
                node_t *add = new_binary(cc, ND_ADD, var, idx, line);
                if (add == NULL) return NULL;
                node_t *d = new_node(cc, ND_DEREF, line);
                d->lhs = add;
                d->ty = &ty_char_s;
                node_t *rhs = new_num(cc, ch, line);
                node_t *as = new_node(cc, ND_ASSIGN, line);
                as->lhs = d;
                as->rhs = rhs;
                as->op = OP_NONE;
                as->ty = &ty_char_s;
                node_t *st = new_node(cc, ND_EXPR_STMT, line);
                st->lhs = as;
                if (head == NULL) head = st; else tail->next = st;
                tail = st;
            }
        } else {
            node_t *vd = new_node(cc, ND_VARDECL, line);
            if (vd == NULL) return NULL;
            vd->sym = sym;
            vd->ty = ty;
            vd->lhs = init;
            if (head == NULL) head = vd; else tail->next = vd;
            tail = vd;
        }

        if (consume_punct(cc, ","))
            continue;
        if (!expect_punct(cc, ";"))
            return NULL;
        break;
    }

    node_t *blk = new_node(cc, ND_BLOCK, line);
    if (blk == NULL) return NULL;
    blk->body = head;
    return blk;
}

static node_t *parse_block(cc_t *cc)
{
    int line = peek(cc)->line;
    if (!expect_punct(cc, "{"))
        return NULL;
    push_scope(cc);
    node_t *head = NULL;
    node_t *tail = NULL;
    while (!is_punct(cc, "}") && peek(cc)->kind != TK_EOF) {
        node_t *s = parse_stmt(cc);
        if (s == NULL) {
            pop_scope(cc);
            return NULL;
        }
        if (head == NULL) head = s; else tail->next = s;
        tail = s;
    }
    pop_scope(cc);
    if (!expect_punct(cc, "}"))
        return NULL;
    node_t *blk = new_node(cc, ND_BLOCK, line);
    if (blk == NULL) return NULL;
    blk->body = head;
    return blk;
}

static node_t *parse_stmt(cc_t *cc)
{
    int line = peek(cc)->line;
    if (is_punct(cc, "{"))
        return parse_block(cc);

    if (is_type_start(cc))
        return parse_decl_stmt(cc);

    if (consume_kw(cc, "if")) {
        if (!expect_punct(cc, "(")) return NULL;
        node_t *c = parse_expr(cc);
        if (c == NULL) return NULL;
        if (!expect_punct(cc, ")")) return NULL;
        node_t *t = parse_stmt(cc);
        if (t == NULL) return NULL;
        node_t *e = NULL;
        if (consume_kw(cc, "else")) {
            e = parse_stmt(cc);
            if (e == NULL) return NULL;
        }
        node_t *n = new_node(cc, ND_IF, line);
        n->cond = c;
        n->then_b = t;
        n->else_b = e;
        return n;
    }

    if (consume_kw(cc, "while")) {
        if (!expect_punct(cc, "(")) return NULL;
        node_t *c = parse_expr(cc);
        if (c == NULL) return NULL;
        if (!expect_punct(cc, ")")) return NULL;
        node_t *b = parse_stmt(cc);
        if (b == NULL) return NULL;
        node_t *n = new_node(cc, ND_WHILE, line);
        n->cond = c;
        n->body = b;
        return n;
    }

    if (consume_kw(cc, "for")) {
        if (!expect_punct(cc, "(")) return NULL;
        push_scope(cc);
        node_t *init = NULL;
        if (consume_punct(cc, ";")) {
            init = NULL;
        } else if (is_type_start(cc)) {
            init = parse_decl_stmt(cc);
            if (init == NULL) { pop_scope(cc); return NULL; }
        } else {
            node_t *e = parse_expr(cc);
            if (e == NULL) { pop_scope(cc); return NULL; }
            if (!expect_punct(cc, ";")) { pop_scope(cc); return NULL; }
            init = new_node(cc, ND_EXPR_STMT, line);
            init->lhs = e;
        }
        node_t *cond = NULL;
        if (!is_punct(cc, ";")) {
            cond = parse_expr(cc);
            if (cond == NULL) { pop_scope(cc); return NULL; }
        }
        if (!expect_punct(cc, ";")) { pop_scope(cc); return NULL; }
        node_t *inc = NULL;
        if (!is_punct(cc, ")")) {
            inc = parse_expr(cc);
            if (inc == NULL) { pop_scope(cc); return NULL; }
        }
        if (!expect_punct(cc, ")")) { pop_scope(cc); return NULL; }
        node_t *b = parse_stmt(cc);
        if (b == NULL) { pop_scope(cc); return NULL; }
        pop_scope(cc);
        node_t *n = new_node(cc, ND_FOR, line);
        n->init = init;
        n->cond = cond;
        n->inc = inc;
        n->body = b;
        return n;
    }

    if (consume_kw(cc, "return")) {
        node_t *n = new_node(cc, ND_RETURN, line);
        if (!is_punct(cc, ";")) {
            n->lhs = parse_expr(cc);
            if (n->lhs == NULL) return NULL;
        }
        if (!expect_punct(cc, ";")) return NULL;
        return n;
    }

    if (consume_kw(cc, "break")) {
        if (!expect_punct(cc, ";")) return NULL;
        return new_node(cc, ND_BREAK, line);
    }

    if (consume_kw(cc, "continue")) {
        if (!expect_punct(cc, ";")) return NULL;
        return new_node(cc, ND_CONTINUE, line);
    }

    if (consume_punct(cc, ";"))
        return new_node(cc, ND_NULL_STMT, line);

    node_t *e = parse_expr(cc);
    if (e == NULL) return NULL;
    if (!expect_punct(cc, ";")) return NULL;
    node_t *n = new_node(cc, ND_EXPR_STMT, line);
    n->lhs = e;
    return n;
}

static bool eval_const(node_t *n, int64_t *out)
{
    if (n == NULL) return false;
    int64_t a = 0, b = 0;
    switch (n->kind) {
    case ND_NUM:
        *out = n->ival;
        return true;
    case ND_NEG:
        if (!eval_const(n->lhs, &a)) return false;
        *out = -a;
        return true;
    case ND_NOT:
        if (!eval_const(n->lhs, &a)) return false;
        *out = !a;
        return true;
    case ND_BITNOT:
        if (!eval_const(n->lhs, &a)) return false;
        *out = ~a;
        return true;
    case ND_CAST:
        if (!eval_const(n->lhs, &a)) return false;
        if (n->ty && n->ty->size == 1) *out = (int8_t)a;
        else if (n->ty && n->ty->size == 4) *out = (int32_t)a;
        else *out = a;
        return true;
    case ND_COND:
        if (!eval_const(n->cond, &a)) return false;
        return eval_const(a ? n->then_b : n->else_b, out);
    default:
        break;
    }
    if (n->kind >= ND_ADD && n->kind <= ND_SHR) {
        if (!eval_const(n->lhs, &a) || !eval_const(n->rhs, &b)) return false;
        switch (n->kind) {
        case ND_ADD: *out = a + b; return true;
        case ND_SUB: *out = a - b; return true;
        case ND_MUL: *out = a * b; return true;
        case ND_DIV: if (b == 0) return false; *out = a / b; return true;
        case ND_MOD: if (b == 0) return false; *out = a % b; return true;
        case ND_EQ: *out = a == b; return true;
        case ND_NE: *out = a != b; return true;
        case ND_LT: *out = a < b; return true;
        case ND_LE: *out = a <= b; return true;
        case ND_GT: *out = a > b; return true;
        case ND_GE: *out = a >= b; return true;
        case ND_LOGAND: *out = a && b; return true;
        case ND_LOGOR: *out = a || b; return true;
        case ND_BITAND: *out = a & b; return true;
        case ND_BITOR: *out = a | b; return true;
        case ND_BITXOR: *out = a ^ b; return true;
        case ND_SHL: *out = a << b; return true;
        case ND_SHR: *out = a >> b; return true;
        default: return false;
        }
    }
    return false;
}

static void parse_global_initializer(cc_t *cc, symbol_t *sym, node_t *init, int line)
{
    if (init == NULL) {
        sym->init_kind = 0;
        return;
    }
    if (init->kind == ND_STR) {
        int id = init->str_id;
        if (sym->ty->kind == TY_ARRAY && sym->ty->base->kind == TY_CHAR) {
            int slen = cc->strings[id].len;
            sym->ty->array_len = slen + 1;
            sym->ty->size = (size_t)(slen + 1);
            sym->init_kind = 3;
            sym->init_str = id;
            return;
        }
        if (sym->ty->kind == TY_PTR) {
            sym->init_kind = 2;
            sym->init_str = id;
            return;
        }
        cc_error(cc, line, "invalid string initializer");
        return;
    }
    int64_t v = 0;
    if (!eval_const(init, &v)) {
        cc_error(cc, line, "global initializer is not constant");
        return;
    }
    sym->init_kind = 1;
    sym->init_val = v;
}

static void parse_function(cc_t *cc, type_t *ret_ty, char *name, int line)
{
    symbol_t *fsym = find_or_create_func(cc, name, line);
    if (fsym == NULL) return;
    if (fsym->defined) {
        cc_error(cc, line, "duplicate function definition");
        return;
    }
    fsym->ty = ret_ty;
    fsym->is_func = true;
    int fid = fsym->fid;
    func_t *fn = &cc->funcs[fid];
    fn->sym = fsym;
    fn->nparams = 0;
    fn->defined = true;
    fsym->defined = true;

    cc->cur_func = fid;
    cc->local_offset = 0;
    cc->scope = NULL;
    push_scope(cc);

    if (!expect_punct(cc, "(")) return;
    if (!consume_punct(cc, ")")) {
        if (is_kw(cc, "void") && peek_n(cc, 1)->kind == TK_PUNCT &&
            tok_text_is(peek_n(cc, 1), ")")) {
            advance(cc);
            advance(cc);
        } else {
            for (;;) {
                type_t *pty = parse_type(cc);
                if (cc->err) return;
                char pname[128];
                type_t *decl = parse_declarator(cc, pty, pname, sizeof(pname), peek(cc)->line);
                if (decl == NULL) return;
                if (decl->kind == TY_ARRAY)
                    decl = ptr_to(cc, decl->base);
                symbol_t *psym = declare_local(cc, pname, decl, line);
                if (psym == NULL) return;
                if (fn->nparams >= 6) {
                    cc_error(cc, line, "too many parameters (max 6)");
                    return;
                }
                fn->params[fn->nparams++] = psym;
                if (consume_punct(cc, ")"))
                    break;
                if (!expect_punct(cc, ","))
                    return;
            }
        }
    }

    if (consume_punct(cc, ";")) {
        // prototype only; mark undefined so calls still resolve by symbol
        fn->defined = false;
        fsym->defined = false;
        pop_scope(cc);
        cc->scope = NULL;
        return;
    }

    node_t *body = parse_block(cc);
    pop_scope(cc);
    cc->scope = NULL;
    if (body == NULL)
        return;
    fn->body = body;
    fn->frame_size = cc->local_offset;
}

static int parse_toplevel(cc_t *cc)
{
    while (peek(cc)->kind != TK_EOF) {
        if (consume_punct(cc, ";"))
            continue;
        int line = peek(cc)->line;
        type_t *base0 = parse_base_type(cc);
        if (cc->err) return -1;
        type_t *t = parse_stars(cc, base0);
        char name[128];
        type_t *ty = parse_declarator(cc, t, name, sizeof(name), line);
        if (ty == NULL) return -1;

        if (is_punct(cc, "(")) {
            parse_function(cc, ty, name, line);
            if (cc->err) return -1;
            continue;
        }

        // global variable declaration list
        for (;;) {
            node_t *init = NULL;
            if (consume_punct(cc, "=")) {
                init = parse_assign(cc);
                if (init == NULL) return -1;
            }
            symbol_t *sym = find_or_create_global(cc, name, line);
            if (sym == NULL) return -1;
            sym->ty = ty;
            sym->is_func = false;
            sym->defined = true;
            parse_global_initializer(cc, sym, init, line);
            if (cc->err) return -1;

            if (consume_punct(cc, ",")) {
                t = parse_stars(cc, base0);
                ty = parse_declarator(cc, t, name, sizeof(name), peek(cc)->line);
                if (ty == NULL) return -1;
                continue;
            }
            if (!expect_punct(cc, ";"))
                return -1;
            break;
        }
    }
    return 0;
}

// ---------------------------------------------------------------------------
// Code generation (x86-64 machine code, direct)
// ---------------------------------------------------------------------------

static void emit8(cc_t *cc, uint8_t b)
{
    if (cc->code_len >= cc->code_cap) {
        size_t ncap = cc->code_cap ? cc->code_cap * 2 : 4096;
        uint8_t *nc = (uint8_t *)realloc(cc->code, ncap);
        if (nc == NULL) {
            cc_error(cc, 0, "out of memory");
            return;
        }
        cc->code = nc;
        cc->code_cap = ncap;
    }
    cc->code[cc->code_len++] = b;
}

static void emit32(cc_t *cc, uint32_t v)
{
    for (int i = 0; i < 4; i++)
        emit8(cc, (uint8_t)(v >> (8 * i)));
}

static void emit64(cc_t *cc, uint64_t v)
{
    for (int i = 0; i < 8; i++)
        emit8(cc, (uint8_t)(v >> (8 * i)));
}

static void add_fixup(cc_t *cc, int kind, size_t off, int id)
{
    if (cc->nfixups >= cc->fixup_cap) {
        int ncap = cc->fixup_cap ? cc->fixup_cap * 2 : 64;
        fixup_t *nf = (fixup_t *)realloc(cc->fixups, (size_t)ncap * sizeof(fixup_t));
        if (nf == NULL) {
            cc_error(cc, 0, "out of memory");
            return;
        }
        cc->fixups = nf;
        cc->fixup_cap = ncap;
    }
    cc->fixups[cc->nfixups].kind = kind;
    cc->fixups[cc->nfixups].off = off;
    cc->fixups[cc->nfixups].id = id;
    cc->nfixups++;
}

static void add_dfix(cc_t *cc, int off, int kind, int id)
{
    if (cc->ndfixes >= cc->dfix_cap) {
        int ncap = cc->dfix_cap ? cc->dfix_cap * 2 : 16;
        dfix_t *nf = (dfix_t *)realloc(cc->dfixes, (size_t)ncap * sizeof(dfix_t));
        if (nf == NULL) {
            cc_error(cc, 0, "out of memory");
            return;
        }
        cc->dfixes = nf;
        cc->dfix_cap = ncap;
    }
    cc->dfixes[cc->ndfixes].off = off;
    cc->dfixes[cc->ndfixes].kind = kind;
    cc->dfixes[cc->ndfixes].id = id;
    cc->ndfixes++;
}

static int new_label(cc_t *cc)
{
    if (cc->nlabels >= cc->label_cap) {
        int ncap = cc->label_cap ? cc->label_cap * 2 : 64;
        int *nl = (int *)realloc(cc->label_pos, (size_t)ncap * sizeof(int));
        if (nl == NULL) {
            cc_error(cc, 0, "out of memory");
            return 0;
        }
        cc->label_pos = nl;
        cc->label_cap = ncap;
    }
    int id = cc->nlabels++;
    cc->label_pos[id] = -1;
    return id;
}

static void bind_label(cc_t *cc, int id)
{
    if (id >= 0 && id < cc->nlabels)
        cc->label_pos[id] = (int)cc->code_len;
}

static void emit_jmp_label(cc_t *cc, int label)
{
    emit8(cc, 0xE9);
    size_t off = cc->code_len;
    emit32(cc, 0);
    add_fixup(cc, 0, off, label);
}

static void emit_jcc_label(cc_t *cc, uint8_t cc_code, int label)
{
    emit8(cc, 0x0F);
    emit8(cc, cc_code);
    size_t off = cc->code_len;
    emit32(cc, 0);
    add_fixup(cc, 0, off, label);
}

static void emit_push_rax(cc_t *cc) { emit8(cc, 0x50); }
static void emit_pop_rax(cc_t *cc) { emit8(cc, 0x58); }
static void emit_pop_rcx(cc_t *cc) { emit8(cc, 0x59); }
static void emit_pop_rdx(cc_t *cc) { emit8(cc, 0x5A); }

static void emit_mov_rcx_rax(cc_t *cc)
{
    emit8(cc, 0x48); emit8(cc, 0x89); emit8(cc, 0xC1); // mov rcx, rax
}

static void emit_mov_rdx_rax(cc_t *cc)
{
    emit8(cc, 0x48); emit8(cc, 0x89); emit8(cc, 0xD0); // mov rax, rdx
}

static void emit_movabs_rax_fixup(cc_t *cc, int kind, int id)
{
    emit8(cc, 0x48); emit8(cc, 0xB8);
    size_t off = cc->code_len;
    emit64(cc, 0);
    add_fixup(cc, kind, off, id);
}

static void emit_movabs_rax_imm(cc_t *cc, uint64_t v)
{
    emit8(cc, 0x48); emit8(cc, 0xB8);
    emit64(cc, v);
}

static void emit_movabs_rcx_imm(cc_t *cc, uint64_t v)
{
    emit8(cc, 0x48); emit8(cc, 0xB9);
    emit64(cc, v);
}

static void emit_lea_rax_rbp(cc_t *cc, int disp)
{
    emit8(cc, 0x48); emit8(cc, 0x8D); emit8(cc, 0x85);
    emit32(cc, (uint32_t)disp);
}

// mov [rbp+disp32], reg64
static void emit_store_reg_rbp(cc_t *cc, int reg, int disp)
{
    uint8_t rex = 0x48;
    if (reg >= 8) rex |= 0x44; // REX.R extends reg field
    emit8(cc, rex);
    emit8(cc, 0x89);
    emit8(cc, (uint8_t)(0x85 | ((reg & 7) << 3)));
    emit32(cc, (uint32_t)disp);
}

static void emit_load_from_rax(cc_t *cc, type_t *ty)
{
    size_t sz = ty ? ty->size : 8;
    if (sz == 1) {
        emit8(cc, 0x48); emit8(cc, 0x0F); emit8(cc, 0xBE); emit8(cc, 0x00); // movsbq (%rax),%rax
    } else if (sz == 4) {
        emit8(cc, 0x48); emit8(cc, 0x63); emit8(cc, 0x00); // movslq (%rax),%rax
    } else {
        emit8(cc, 0x48); emit8(cc, 0x8B); emit8(cc, 0x00); // mov (%rax),%rax
    }
}

static void emit_store_rax_to_rcx(cc_t *cc, type_t *ty)
{
    size_t sz = ty ? ty->size : 8;
    if (sz == 1) {
        emit8(cc, 0x88); emit8(cc, 0x01); // mov %al,(%rcx)
    } else if (sz == 4) {
        emit8(cc, 0x89); emit8(cc, 0x01); // mov %eax,(%rcx)
    } else {
        emit8(cc, 0x48); emit8(cc, 0x89); emit8(cc, 0x01); // mov %rax,(%rcx)
    }
}

static void emit_scale_rcx(cc_t *cc, size_t elem_size)
{
    int sh = 0;
    if (elem_size == 2) sh = 1;
    else if (elem_size == 4) sh = 2;
    else if (elem_size == 8) sh = 3;
    if (sh > 0) {
        emit8(cc, 0x48); emit8(cc, 0xC1); emit8(cc, 0xE1); emit8(cc, (uint8_t)sh);
    }
}

static void emit_scale_rax(cc_t *cc, size_t elem_size)
{
    int sh = 0;
    if (elem_size == 2) sh = 1;
    else if (elem_size == 4) sh = 2;
    else if (elem_size == 8) sh = 3;
    if (sh > 0) {
        emit8(cc, 0x48); emit8(cc, 0xC1); emit8(cc, 0xE0); emit8(cc, (uint8_t)sh);
    }
}

static void emit_unscale_rax(cc_t *cc, size_t elem_size)
{
    int sh = 0;
    if (elem_size == 2) sh = 1;
    else if (elem_size == 4) sh = 2;
    else if (elem_size == 8) sh = 3;
    if (sh > 0) {
        emit8(cc, 0x48); emit8(cc, 0xC1); emit8(cc, 0xF8); emit8(cc, (uint8_t)sh);
    }
}

// rax = rax OP rcx, with pointer scaling for ADD/SUB.
static void emit_binop(cc_t *cc, node_kind_t kind, type_t *lty, type_t *rty)
{
    bool lp = is_ptrish(lty);
    bool rp = is_ptrish(rty);
    if (kind == ND_ADD) {
        if (lp && is_intish(rty))
            emit_scale_rcx(cc, decay_type(cc, lty)->base ? decay_type(cc, lty)->base->size : 1);
        else if (rp && is_intish(lty))
            emit_scale_rax(cc, decay_type(cc, rty)->base ? decay_type(cc, rty)->base->size : 1);
        emit8(cc, 0x48); emit8(cc, 0x01); emit8(cc, 0xC8); // add rcx, rax
        return;
    }
    if (kind == ND_SUB) {
        if (lp && is_intish(rty)) {
            emit_scale_rcx(cc, decay_type(cc, lty)->base ? decay_type(cc, lty)->base->size : 1);
            emit8(cc, 0x48); emit8(cc, 0x29); emit8(cc, 0xC8); // sub rcx, rax
            return;
        }
        if (lp && rp) {
            emit8(cc, 0x48); emit8(cc, 0x29); emit8(cc, 0xC8);
            emit_unscale_rax(cc, decay_type(cc, lty)->base ? decay_type(cc, lty)->base->size : 1);
            return;
        }
        emit8(cc, 0x48); emit8(cc, 0x29); emit8(cc, 0xC8);
        return;
    }
    switch (kind) {
    case ND_MUL:
        emit8(cc, 0x48); emit8(cc, 0x0F); emit8(cc, 0xAF); emit8(cc, 0xC1); // imul rcx, rax
        break;
    case ND_DIV:
        emit8(cc, 0x48); emit8(cc, 0x99); // cqo
        emit8(cc, 0x48); emit8(cc, 0xF7); emit8(cc, 0xF9); // idiv rcx
        break;
    case ND_MOD:
        emit8(cc, 0x48); emit8(cc, 0x99);
        emit8(cc, 0x48); emit8(cc, 0xF7); emit8(cc, 0xF9);
        emit_mov_rdx_rax(cc);
        break;
    case ND_BITAND:
        emit8(cc, 0x48); emit8(cc, 0x21); emit8(cc, 0xC8);
        break;
    case ND_BITOR:
        emit8(cc, 0x48); emit8(cc, 0x09); emit8(cc, 0xC8);
        break;
    case ND_BITXOR:
        emit8(cc, 0x48); emit8(cc, 0x31); emit8(cc, 0xC8);
        break;
    case ND_SHL:
        emit8(cc, 0x48); emit8(cc, 0xD3); emit8(cc, 0xE0); // shl rax, cl
        break;
    case ND_SHR:
        emit8(cc, 0x48); emit8(cc, 0xD3); emit8(cc, 0xF8); // sar rax, cl
        break;
    default:
        break;
    }
}

static node_kind_t compound_to_kind(int op)
{
    switch (op) {
    case OP_ADD: return ND_ADD;
    case OP_SUB: return ND_SUB;
    case OP_MUL: return ND_MUL;
    case OP_DIV: return ND_DIV;
    case OP_MOD: return ND_MOD;
    case OP_AND: return ND_BITAND;
    case OP_OR: return ND_BITOR;
    case OP_XOR: return ND_BITXOR;
    case OP_SHL: return ND_SHL;
    case OP_SHR: return ND_SHR;
    default: return ND_ADD;
    }
}

static void gen_expr(cc_t *cc, node_t *n);
static void gen_stmt(cc_t *cc, node_t *n);
static void gen_vardecl(cc_t *cc, node_t *n);

static void gen_addr(cc_t *cc, node_t *n)
{
    if (n == NULL || cc->err)
        return;
    switch (n->kind) {
    case ND_VAR:
        if (n->sym->is_local) {
            emit_lea_rax_rbp(cc, -n->sym->offset);
        } else {
            emit_movabs_rax_fixup(cc, 2, n->sym->gid);
        }
        return;
    case ND_DEREF:
        gen_expr(cc, n->lhs);
        return;
    default:
        cc_error(cc, n->line, "not an lvalue");
        return;
    }
}

static void gen_expr(cc_t *cc, node_t *n)
{
    if (n == NULL || cc->err)
        return;
    switch (n->kind) {
    case ND_NUM:
        emit_movabs_rax_imm(cc, (uint64_t)n->ival);
        return;
    case ND_STR:
        emit_movabs_rax_fixup(cc, 3, n->str_id);
        return;
    case ND_VAR:
        if (n->sym->is_func) {
            cc_error(cc, n->line, "function used as value");
            return;
        }
        if (n->sym->ty->kind == TY_ARRAY) {
            gen_addr(cc, n);
            return;
        }
        gen_addr(cc, n);
        emit_load_from_rax(cc, n->sym->ty);
        return;
    case ND_ADDR:
        gen_addr(cc, n->lhs);
        return;
    case ND_DEREF:
        gen_expr(cc, n->lhs);
        if (n->ty->kind != TY_ARRAY)
            emit_load_from_rax(cc, n->ty);
        return;
    case ND_CAST:
        gen_expr(cc, n->lhs);
        if (n->ty != NULL) {
            if (n->ty->size == 1) {
                emit8(cc, 0x48); emit8(cc, 0x0F); emit8(cc, 0xBE); emit8(cc, 0xC0); // movsbq al,rax
            } else if (n->ty->size == 4) {
                emit8(cc, 0x48); emit8(cc, 0x63); emit8(cc, 0xC0); // movslq eax,rax
            }
        }
        return;
    case ND_NEG:
        gen_expr(cc, n->lhs);
        emit8(cc, 0x48); emit8(cc, 0xF7); emit8(cc, 0xD8); // neg rax
        return;
    case ND_BITNOT:
        gen_expr(cc, n->lhs);
        emit8(cc, 0x48); emit8(cc, 0xF7); emit8(cc, 0xD0); // not rax
        return;
    case ND_NOT:
        gen_expr(cc, n->lhs);
        emit8(cc, 0x48); emit8(cc, 0x85); emit8(cc, 0xC0); // test rax,rax
        emit8(cc, 0x0F); emit8(cc, 0x94); emit8(cc, 0xC0); // sete al
        emit8(cc, 0x48); emit8(cc, 0x0F); emit8(cc, 0xB6); emit8(cc, 0xC0); // movzbq al,rax
        return;
    case ND_COMMA:
        gen_expr(cc, n->lhs);
        gen_expr(cc, n->rhs);
        return;
    case ND_COND: {
        int lelse = new_label(cc);
        int lend = new_label(cc);
        gen_expr(cc, n->cond);
        emit8(cc, 0x48); emit8(cc, 0x85); emit8(cc, 0xC0);
        emit_jcc_label(cc, 0x84, lelse);
        gen_expr(cc, n->then_b);
        emit_jmp_label(cc, lend);
        bind_label(cc, lelse);
        gen_expr(cc, n->else_b);
        bind_label(cc, lend);
        return;
    }
    case ND_LOGAND: {
        int lfalse = new_label(cc);
        int lend = new_label(cc);
        gen_expr(cc, n->lhs);
        emit8(cc, 0x48); emit8(cc, 0x85); emit8(cc, 0xC0);
        emit_jcc_label(cc, 0x84, lfalse);
        gen_expr(cc, n->rhs);
        emit8(cc, 0x48); emit8(cc, 0x85); emit8(cc, 0xC0);
        emit_jcc_label(cc, 0x84, lfalse);
        emit8(cc, 0xB8); emit32(cc, 1);
        emit_jmp_label(cc, lend);
        bind_label(cc, lfalse);
        emit8(cc, 0x31); emit8(cc, 0xC0);
        bind_label(cc, lend);
        return;
    }
    case ND_LOGOR: {
        int ltrue = new_label(cc);
        int lend = new_label(cc);
        gen_expr(cc, n->lhs);
        emit8(cc, 0x48); emit8(cc, 0x85); emit8(cc, 0xC0);
        emit_jcc_label(cc, 0x85, ltrue);
        gen_expr(cc, n->rhs);
        emit8(cc, 0x48); emit8(cc, 0x85); emit8(cc, 0xC0);
        emit_jcc_label(cc, 0x85, ltrue);
        emit8(cc, 0x31); emit8(cc, 0xC0);
        emit_jmp_label(cc, lend);
        bind_label(cc, ltrue);
        emit8(cc, 0xB8); emit32(cc, 1);
        bind_label(cc, lend);
        return;
    }
    case ND_EQ: case ND_NE: case ND_LT: case ND_LE: case ND_GT: case ND_GE: {
        gen_expr(cc, n->lhs);
        emit_push_rax(cc);
        gen_expr(cc, n->rhs);
        emit_mov_rcx_rax(cc);
        emit_pop_rax(cc);
        emit8(cc, 0x48); emit8(cc, 0x39); emit8(cc, 0xC8); // cmp rax, rcx
        uint8_t code = 0x94;
        if (n->kind == ND_NE) code = 0x95;
        else if (n->kind == ND_LT) code = 0x9C;
        else if (n->kind == ND_LE) code = 0x9E;
        else if (n->kind == ND_GT) code = 0x9F;
        else if (n->kind == ND_GE) code = 0x9D;
        emit8(cc, 0x0F); emit8(cc, code); emit8(cc, 0xC0); // setcc al
        emit8(cc, 0x48); emit8(cc, 0x0F); emit8(cc, 0xB6); emit8(cc, 0xC0);
        return;
    }
    case ND_ADD: case ND_SUB: case ND_MUL: case ND_DIV: case ND_MOD:
    case ND_BITAND: case ND_BITOR: case ND_BITXOR: case ND_SHL: case ND_SHR:
        gen_expr(cc, n->lhs);
        emit_push_rax(cc);
        gen_expr(cc, n->rhs);
        emit_mov_rcx_rax(cc);
        emit_pop_rax(cc);
        emit_binop(cc, n->kind, n->lhs->ty, n->rhs->ty);
        return;
    case ND_ASSIGN: {
        gen_addr(cc, n->lhs);
        emit_push_rax(cc);
        if (n->op == OP_NONE) {
            gen_expr(cc, n->rhs);
            emit_pop_rcx(cc);
            emit_store_rax_to_rcx(cc, n->lhs->ty);
        } else {
            emit_load_from_rax(cc, n->lhs->ty);
            emit_push_rax(cc);
            gen_expr(cc, n->rhs);
            emit_mov_rcx_rax(cc);
            emit_pop_rax(cc);
            emit_binop(cc, compound_to_kind(n->op), n->lhs->ty, n->rhs->ty);
            emit_pop_rcx(cc);
            emit_store_rax_to_rcx(cc, n->lhs->ty);
        }
        return;
    }
    case ND_PREINC: case ND_PREDEC: case ND_POSTINC: case ND_POSTDEC: {
        bool inc = (n->kind == ND_PREINC || n->kind == ND_POSTINC);
        bool post = (n->kind == ND_POSTINC || n->kind == ND_POSTDEC);
        gen_addr(cc, n->lhs);
        emit_push_rax(cc);
        emit_load_from_rax(cc, n->lhs->ty);
        emit_push_rax(cc);
        size_t step = 1;
        if (is_ptrish(n->lhs->ty)) {
            type_t *dt = decay_type(cc, n->lhs->ty);
            step = dt->base ? dt->base->size : 1;
        }
        if (step > 127) step = 1;
        if (inc) {
            emit8(cc, 0x48); emit8(cc, 0x83); emit8(cc, 0xC0); emit8(cc, (uint8_t)step); // add rax, imm8
        } else {
            emit8(cc, 0x48); emit8(cc, 0x83); emit8(cc, 0xE8); emit8(cc, (uint8_t)step); // sub rax, imm8
        }
        emit_pop_rdx(cc); // old value
        emit_pop_rcx(cc); // address
        emit_store_rax_to_rcx(cc, n->lhs->ty);
        if (post)
            emit_mov_rdx_rax(cc);
        return;
    }
    case ND_CALL: {
        for (int i = n->nargs - 1; i >= 0; i--) {
            gen_expr(cc, n->args[i]);
            emit_push_rax(cc);
        }
        static const uint8_t pop_lo[6] = {0x5F, 0x5E, 0x5A, 0x59, 0, 0}; // rdi rsi rdx rcx
        for (int i = 0; i < n->nargs; i++) {
            if (i < 4) {
                emit8(cc, pop_lo[i]);
            } else if (i == 4) {
                emit8(cc, 0x41); emit8(cc, 0x58); // pop r8
            } else {
                emit8(cc, 0x41); emit8(cc, 0x59); // pop r9
            }
        }
        emit8(cc, 0xE8);
        size_t off = cc->code_len;
        emit32(cc, 0);
        add_fixup(cc, 1, off, n->sym->fid);
        return;
    }
    default:
        cc_error(cc, n->line, "unsupported expression");
        return;
    }
}

static void gen_stmt(cc_t *cc, node_t *n)
{
    if (n == NULL || cc->err)
        return;
    switch (n->kind) {
    case ND_BLOCK:
        for (node_t *s = n->body; s != NULL; s = s->next)
            gen_stmt(cc, s);
        return;
    case ND_NULL_STMT:
        return;
    case ND_EXPR_STMT:
        gen_expr(cc, n->lhs);
        return;
    case ND_VARDECL:
        gen_vardecl(cc, n);
        return;
    case ND_IF: {
        int lelse = new_label(cc);
        int lend = new_label(cc);
        gen_expr(cc, n->cond);
        emit8(cc, 0x48); emit8(cc, 0x85); emit8(cc, 0xC0);
        emit_jcc_label(cc, 0x84, lelse);
        gen_stmt(cc, n->then_b);
        if (n->else_b != NULL) {
            emit_jmp_label(cc, lend);
            bind_label(cc, lelse);
            gen_stmt(cc, n->else_b);
            bind_label(cc, lend);
        } else {
            bind_label(cc, lelse);
        }
        return;
    }
    case ND_WHILE: {
        int lbegin = new_label(cc);
        int lend = new_label(cc);
        bind_label(cc, lbegin);
        gen_expr(cc, n->cond);
        emit8(cc, 0x48); emit8(cc, 0x85); emit8(cc, 0xC0);
        emit_jcc_label(cc, 0x84, lend);
        if (cc->break_sp < 64) {
            cc->break_labels[cc->break_sp] = lend;
            cc->cont_labels[cc->cont_sp++] = lbegin;
            cc->break_sp++;
        }
        gen_stmt(cc, n->body);
        if (cc->break_sp > 0) { cc->break_sp--; cc->cont_sp--; }
        emit_jmp_label(cc, lbegin);
        bind_label(cc, lend);
        return;
    }
    case ND_FOR: {
        int lbegin = new_label(cc);
        int linc = new_label(cc);
        int lend = new_label(cc);
        gen_stmt(cc, n->init);
        bind_label(cc, lbegin);
        if (n->cond != NULL) {
            gen_expr(cc, n->cond);
            emit8(cc, 0x48); emit8(cc, 0x85); emit8(cc, 0xC0);
            emit_jcc_label(cc, 0x84, lend);
        }
        if (cc->break_sp < 64) {
            cc->break_labels[cc->break_sp] = lend;
            cc->cont_labels[cc->cont_sp++] = linc;
            cc->break_sp++;
        }
        gen_stmt(cc, n->body);
        if (cc->break_sp > 0) { cc->break_sp--; cc->cont_sp--; }
        bind_label(cc, linc);
        if (n->inc != NULL)
            gen_expr(cc, n->inc);
        emit_jmp_label(cc, lbegin);
        bind_label(cc, lend);
        return;
    }
    case ND_RETURN:
        if (n->lhs != NULL)
            gen_expr(cc, n->lhs);
        emit_jmp_label(cc, cc->epilogue_label);
        return;
    case ND_BREAK:
        if (cc->break_sp <= 0) {
            cc_error(cc, n->line, "break outside loop");
            return;
        }
        emit_jmp_label(cc, cc->break_labels[cc->break_sp - 1]);
        return;
    case ND_CONTINUE:
        if (cc->cont_sp <= 0) {
            cc_error(cc, n->line, "continue outside loop");
            return;
        }
        emit_jmp_label(cc, cc->cont_labels[cc->cont_sp - 1]);
        return;
    default:
        cc_error(cc, n->line, "unsupported statement");
        return;
    }
}

// Forward: variable declaration codegen is handled here so gen_stmt stays tidy.
static void gen_vardecl(cc_t *cc, node_t *n)
{
    symbol_t *sym = n->sym;
    if (sym->ty->kind == TY_ARRAY) {
        // Zero the array byte-by-byte (small arrays; keeps code tiny).
        if (sym->is_local)
            emit_lea_rax_rbp(cc, -sym->offset);
        else
            emit_movabs_rax_fixup(cc, 2, sym->gid);
        emit_push_rax(cc);
        emit_movabs_rcx_imm(cc, sym->ty->size);
        emit_pop_rax(cc);
        emit8(cc, 0x31); emit8(cc, 0xD2); // xor edx,edx
        int lloop = new_label(cc);
        bind_label(cc, lloop);
        emit8(cc, 0x88); emit8(cc, 0x10); // mov %dl,(%rax)
        emit8(cc, 0x48); emit8(cc, 0xFF); emit8(cc, 0xC0); // inc rax
        emit8(cc, 0x48); emit8(cc, 0xFF); emit8(cc, 0xC9); // dec rcx
        emit_jcc_label(cc, 0x85, lloop); // jnz
        if (n->lhs != NULL) {
            // (local array initializers are desugared by the parser)
        }
        return;
    }
    if (sym->is_local)
        emit_lea_rax_rbp(cc, -sym->offset);
    else
        emit_movabs_rax_fixup(cc, 2, sym->gid);
    emit_push_rax(cc);
    if (n->lhs != NULL) {
        gen_expr(cc, n->lhs);
    } else {
        emit8(cc, 0x31); emit8(cc, 0xC0); // xor eax,eax
    }
    emit_pop_rcx(cc);
    emit_store_rax_to_rcx(cc, sym->ty);
}

static void gen_function(cc_t *cc, int fid)
{
    func_t *fn = &cc->funcs[fid];
    if (!fn->defined || fn->body == NULL)
        return;
    fn->code_off = (int)cc->code_len;
    cc->cur_func = fid;

    emit8(cc, 0x55); // push rbp
    emit8(cc, 0x48); emit8(cc, 0x89); emit8(cc, 0xE5); // mov rbp, rsp
    size_t frame = align_up((size_t)fn->frame_size, 16);
    if (frame > 0) {
        emit8(cc, 0x48); emit8(cc, 0x81); emit8(cc, 0xEC);
        emit32(cc, (uint32_t)frame);
    }
    static const int arg_regs[6] = {7, 6, 2, 1, 8, 9}; // rdi rsi rdx rcx r8 r9
    for (int i = 0; i < fn->nparams && i < 6; i++)
        emit_store_reg_rbp(cc, arg_regs[i], -fn->params[i]->offset);

    int ep = new_label(cc);
    cc->epilogue_label = ep;
    int saved_break = cc->break_sp;
    int saved_cont = cc->cont_sp;
    cc->break_sp = 0;
    cc->cont_sp = 0;

    // gen_stmt handles ND_VARDECL via gen_vardecl? We need to wire it:
    // gen_stmt has a stub for ND_VARDECL that does nothing. Instead walk with a
    // patched statement generator below: simplest is to handle in gen_stmt.
    gen_stmt(cc, fn->body);

    cc->break_sp = saved_break;
    cc->cont_sp = saved_cont;

    emit8(cc, 0x31); emit8(cc, 0xC0); // xor eax,eax
    bind_label(cc, ep);
    emit8(cc, 0x48); emit8(cc, 0x89); emit8(cc, 0xEC); // mov rsp, rbp
    emit8(cc, 0x5D); // pop rbp
    emit8(cc, 0xC3); // ret
}

// ---------------------------------------------------------------------------
// Data layout + ELF emission
// ---------------------------------------------------------------------------

static void write_le(uint8_t *p, uint64_t v, int n)
{
    for (int i = 0; i < n; i++)
        p[i] = (uint8_t)(v >> (8 * i));
}

static int emit_elf(cc_t *cc, uint64_t text_base, tinycc_result_t *out)
{
    // Locate main and emit the _start stub if present.
    int main_fid = -1;
    for (int i = 0; i < cc->nfuncs; i++) {
        if (strcmp(cc->funcs[i].sym->name, "main") == 0 && cc->funcs[i].defined)
            main_fid = i;
    }

    uint64_t entry = 0;
    int first_fid = -1;
    for (int i = 0; i < cc->nfuncs; i++) {
        if (cc->funcs[i].defined) {
            if (first_fid < 0)
                first_fid = i;
            gen_function(cc, i);
            if (cc->err)
                return -1;
        }
    }

    if (main_fid >= 0) {
        entry = text_base + cc->code_len;
        // call main
        emit8(cc, 0xE8);
        size_t call_off = cc->code_len;
        emit32(cc, 0);
        add_fixup(cc, 1, call_off, main_fid);
        // End the user task via syscall set 0 / handler 7 (task_end_syscall),
        // then spin if it somehow returns.
        emit8(cc, 0x45); emit8(cc, 0x31); emit8(cc, 0xED); // xor r13d,r13d
        emit8(cc, 0x41); emit8(cc, 0xBC); emit32(cc, 7);   // mov r12d,7
        emit8(cc, 0x0F); emit8(cc, 0x05);                  // syscall
        emit8(cc, 0xEB); emit8(cc, 0xFE);                  // jmp $
    } else if (first_fid >= 0) {
        entry = text_base + (uint64_t)cc->funcs[first_fid].code_off;
    } else {
        cc_error(cc, 0, "no functions to compile");
        return -1;
    }

    size_t text_len = cc->code_len;
    uint64_t data_base = align_up(text_base + text_len, 4096);

    // Layout globals.
    size_t data_cursor = 0;
    for (int i = 0; i < cc->nglobals; i++) {
        symbol_t *g = cc->globals[i];
        if (!g->defined) {
            cc_error(cc, 0, "undefined global variable");
            return -1;
        }
        if (g->ty->kind == TY_ARRAY && g->ty->array_len < 0) {
            cc_error(cc, 0, "incomplete global array");
            return -1;
        }
        size_t al = g->ty->align;
        if (al < 1) al = 1;
        data_cursor = align_up(data_cursor, al);
        g->data_off = (int)data_cursor;
        data_cursor += g->ty->size;
    }
    // Layout string literals.
    for (int i = 0; i < cc->nstrings; i++) {
        cc->strings[i].off = (int)data_cursor;
        data_cursor += (size_t)cc->strings[i].len + 1;
    }
    size_t data_len = data_cursor;
    size_t data_alloc = data_len ? data_len : 1;
    uint8_t *data = (uint8_t *)malloc(data_alloc);
    if (data == NULL) {
        cc_error(cc, 0, "out of memory");
        return -1;
    }
    memset(data, 0, data_alloc);

    // Fill globals.
    for (int i = 0; i < cc->nglobals; i++) {
        symbol_t *g = cc->globals[i];
        uint8_t *dst = data + g->data_off;
        if (g->init_kind == 1) {
            if (g->ty->kind == TY_ARRAY) {
                cc_error(cc, 0, "array global needs a string initializer");
                free(data);
                return -1;
            }
            size_t sz = g->ty->size;
            if (sz != 1 && sz != 4 && sz != 8) {
                cc_error(cc, 0, "unsupported global initializer size");
                free(data);
                return -1;
            }
            write_le(dst, (uint64_t)g->init_val, (int)sz);
        } else if (g->init_kind == 2) {
            add_dfix(cc, g->data_off, 3, g->init_str);
        } else if (g->init_kind == 3) {
            strlit_t *sl = &cc->strings[g->init_str];
            for (int j = 0; j <= sl->len; j++)
                dst[j] = (uint8_t)sl->data[j];
        }
    }
    // Copy strings into .data.
    for (int i = 0; i < cc->nstrings; i++) {
        strlit_t *sl = &cc->strings[i];
        uint8_t *dst = data + sl->off;
        for (int j = 0; j <= sl->len; j++)
            dst[j] = (uint8_t)sl->data[j];
    }

    // Resolve code fixups.
    for (int i = 0; i < cc->nfixups; i++) {
        fixup_t *f = &cc->fixups[i];
        uint8_t *p = cc->code + f->off;
        if (f->kind == 0) {
            if (f->id < 0 || f->id >= cc->nlabels || cc->label_pos[f->id] < 0) {
                cc_error(cc, 0, "unbound label");
                free(data);
                return -1;
            }
            int32_t rel = (int32_t)((int64_t)cc->label_pos[f->id] - (int64_t)(f->off + 4));
            write_le(p, (uint32_t)rel, 4);
        } else if (f->kind == 1) {
            if (f->id < 0 || f->id >= cc->nfuncs || cc->funcs[f->id].code_off < 0) {
                cc_error(cc, 0, "call to undefined function");
                free(data);
                return -1;
            }
            int32_t rel = (int32_t)((int64_t)cc->funcs[f->id].code_off - (int64_t)(f->off + 4));
            write_le(p, (uint32_t)rel, 4);
        } else if (f->kind == 2) {
            if (f->id < 0 || f->id >= cc->nglobals) {
                cc_error(cc, 0, "bad global reference");
                free(data);
                return -1;
            }
            uint64_t addr = data_base + (uint64_t)cc->globals[f->id]->data_off;
            write_le(p, addr, 8);
        } else if (f->kind == 3) {
            if (f->id < 0 || f->id >= cc->nstrings) {
                cc_error(cc, 0, "bad string reference");
                free(data);
                return -1;
            }
            uint64_t addr = data_base + (uint64_t)cc->strings[f->id].off;
            write_le(p, addr, 8);
        }
    }
    for (int i = 0; i < cc->ndfixes; i++) {
        dfix_t *f = &cc->dfixes[i];
        uint64_t addr = data_base + (uint64_t)cc->strings[f->id].off;
        write_le(data + f->off, addr, 8);
    }

    // Build ELF file.
    const char shstr[] = "\0.text\0.data\0.shstrtab\0";
    const size_t shstr_len = sizeof(shstr) - 1;
    size_t text_off = 64;
    size_t data_off = align_up(text_off + text_len, 16);
    size_t shstr_off = align_up(data_off + data_len, 16);
    size_t shoff = align_up(shstr_off + shstr_len, 8);
    size_t total = shoff + 4 * 64;

    uint8_t *elf = (uint8_t *)malloc(total);
    if (elf == NULL) {
        cc_error(cc, 0, "out of memory");
        free(data);
        return -1;
    }
    memset(elf, 0, total);

    // ELF header
    elf[0] = 0x7F; elf[1] = 'E'; elf[2] = 'L'; elf[3] = 'F';
    elf[4] = 2; // ELFCLASS64
    elf[5] = 1; // ELFDATA2LSB
    elf[6] = 1; // EV_CURRENT
    write_le(elf + 16, ET_EXEC, 2);
    write_le(elf + 18, EM_x86_64, 2);
    write_le(elf + 20, EV_CURRENT, 4);
    write_le(elf + 24, entry, 8);
    write_le(elf + 32, 0, 8); // e_phoff
    write_le(elf + 40, shoff, 8);
    write_le(elf + 48, 0, 4); // e_flags
    write_le(elf + 52, 64, 2); // e_ehsize
    write_le(elf + 54, 0, 2); // e_phentsize
    write_le(elf + 56, 0, 2); // e_phnum
    write_le(elf + 58, 64, 2); // e_shentsize
    write_le(elf + 60, 4, 2); // e_shnum
    write_le(elf + 62, 3, 2); // e_shstrndx

    if (text_len) memcpy(elf + text_off, cc->code, text_len);
    if (data_len) memcpy(elf + data_off, data, data_len);
    memcpy(elf + shstr_off, shstr, shstr_len);

    // Section headers
    uint8_t *sh = elf + shoff;
    // [1] .text
    write_le(sh + 64 + 0, 1, 4); // sh_name ".text"
    write_le(sh + 64 + 4, SHT_PROGBITS, 4);
    write_le(sh + 64 + 8, SHF_ALLOC | SHF_EXECINSTR, 8);
    write_le(sh + 64 + 16, text_base, 8);
    write_le(sh + 64 + 24, text_off, 8);
    write_le(sh + 64 + 32, text_len, 8);
    write_le(sh + 64 + 48, 16, 8); // align
    // [2] .data
    write_le(sh + 128 + 0, 7, 4); // ".data"
    write_le(sh + 128 + 4, SHT_PROGBITS, 4);
    write_le(sh + 128 + 8, SHF_ALLOC | SHF_WRITE, 8);
    write_le(sh + 128 + 16, data_base, 8);
    write_le(sh + 128 + 24, data_off, 8);
    write_le(sh + 128 + 32, data_len, 8);
    write_le(sh + 128 + 48, 16, 8);
    // [3] .shstrtab
    write_le(sh + 192 + 0, 13, 4);
    write_le(sh + 192 + 4, SHT_STRTAB, 4);
    write_le(sh + 192 + 8, 0, 8);
    write_le(sh + 192 + 16, 0, 8);
    write_le(sh + 192 + 24, shstr_off, 8);
    write_le(sh + 192 + 32, shstr_len, 8);
    write_le(sh + 192 + 48, 1, 8);

    // Populate result.
    out->elf = elf;
    out->elf_len = total;
    out->entry = entry;
    out->text_addr = text_base;
    out->data_addr = data_base;
    out->text_len = text_len;
    out->data_len = data_len;

    out->text = (uint8_t *)malloc(text_len ? text_len : 1);
    out->data = (uint8_t *)malloc(data_alloc);
    if (out->text == NULL || out->data == NULL) {
        cc_error(cc, 0, "out of memory");
        free(data);
        return -1;
    }
    if (text_len) memcpy(out->text, cc->code, text_len);
    memcpy(out->data, data, data_alloc);
    free(data);

    // Symbols: defined functions + defined globals.
    size_t nsyms = 0;
    for (int i = 0; i < cc->nfuncs; i++)
        if (cc->funcs[i].defined) nsyms++;
    for (int i = 0; i < cc->nglobals; i++)
        if (cc->globals[i]->defined) nsyms++;
    out->sym_names = (char **)malloc(nsyms * sizeof(char *) + 1);
    out->syms = (tinycc_symbol_t *)malloc(nsyms * sizeof(tinycc_symbol_t) + 1);
    if (out->sym_names == NULL || out->syms == NULL) {
        cc_error(cc, 0, "out of memory");
        return -1;
    }
    size_t si = 0;
    for (int i = 0; i < cc->nfuncs; i++) {
        func_t *fn = &cc->funcs[i];
        if (!fn->defined) continue;
        int nl = (int)strlen(fn->sym->name);
        char *nm = (char *)malloc((size_t)nl + 1);
        if (nm == NULL) { cc_error(cc, 0, "out of memory"); return -1; }
        for (int j = 0; j <= nl; j++) nm[j] = fn->sym->name[j];
        out->sym_names[si] = nm;
        out->syms[si].addr = text_base + (uint64_t)fn->code_off;
        out->syms[si].size = 0;
        out->syms[si].kind = 1;
        si++;
    }
    for (int i = 0; i < cc->nglobals; i++) {
        symbol_t *g = cc->globals[i];
        if (!g->defined) continue;
        int nl = (int)strlen(g->name);
        char *nm = (char *)malloc((size_t)nl + 1);
        if (nm == NULL) { cc_error(cc, 0, "out of memory"); return -1; }
        for (int j = 0; j <= nl; j++) nm[j] = g->name[j];
        out->sym_names[si] = nm;
        out->syms[si].addr = data_base + (uint64_t)g->data_off;
        out->syms[si].size = g->ty->size;
        out->syms[si].kind = 2;
        si++;
    }
    out->nsyms = si;
    return 0;
}

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------

void tinycc_result_free(tinycc_result_t *res)
{
    if (res == NULL)
        return;
    if (res->sym_names != NULL) {
        for (size_t i = 0; i < res->nsyms; i++)
            free(res->sym_names[i]);
        free(res->sym_names);
    }
    free(res->syms);
    free(res->elf);
    free(res->text);
    free(res->data);
    res->elf = NULL;
    res->text = NULL;
    res->data = NULL;
    res->sym_names = NULL;
    res->syms = NULL;
    res->nsyms = 0;
    res->elf_len = 0;
}

int tinycc_find_symbol(const tinycc_result_t *res, const char *name,
                       uint64_t *addr, uint64_t *size, int *kind)
{
    if (res == NULL || name == NULL)
        return -1;
    for (size_t i = 0; i < res->nsyms; i++) {
        if (strcmp(res->sym_names[i], name) == 0) {
            if (addr) *addr = res->syms[i].addr;
            if (size) *size = res->syms[i].size;
            if (kind) *kind = res->syms[i].kind;
            return 0;
        }
    }
    return -1;
}

static void cc_cleanup(cc_t *cc)
{
    arena_free(cc);
    free(cc->toks);
    free(cc->code);
    free(cc->label_pos);
    free(cc->globals);
    free(cc->funcs);
    free(cc->strings);
    free(cc->fixups);
    free(cc->dfixes);
}

int tinycc_compile_at(const char *src, uint64_t text_base, tinycc_result_t *out)
{
    if (out == NULL)
        return -1;
    memset(out, 0, sizeof(*out));
    if (src == NULL) {
        memcpy(out->err, "null source", 12);
        return -1;
    }

    cc_t cc;
    memset(&cc, 0, sizeof(cc));
    cc.src = src;
    cc.src_len = strlen(src);
    cc.text_base = text_base;
    cc.out = out;
    cc.cur_func = -1;
    cc.epilogue_label = -1;

    int rc = 0;
    if (lex_source(&cc) != 0) {
        rc = -1;
    } else if (parse_toplevel(&cc) != 0) {
        rc = -1;
    } else if (emit_elf(&cc, text_base, out) != 0) {
        rc = -1;
    }

    if (cc.err) {
        rc = -1;
        int i = 0;
        while (cc.err_msg[i] != 0 && i < 159) {
            out->err[i] = cc.err_msg[i];
            i++;
        }
        out->err[i] = 0;
        out->line = cc.err_line;
    }
    cc_cleanup(&cc);

    if (rc != 0) {
        tinycc_result_free(out);
        // Preserve error text across free.
        if (cc.err_msg[0] != 0) {
            int i = 0;
            while (cc.err_msg[i] != 0 && i < 159) {
                out->err[i] = cc.err_msg[i];
                i++;
            }
            out->err[i] = 0;
            out->line = cc.err_line;
        } else if (out->err[0] == 0) {
            memcpy(out->err, "compile failed", 15);
        }
        return -1;
    }
    return 0;
}

int tinycc_compile(const char *src, tinycc_result_t *out)
{
    return tinycc_compile_at(src, 0x400000ULL, out);
}
