// Copyright (c) 2026 Himanshu Goel
// MIT License
//
// TinyCC: a compact in-OS C-subset compiler that emits x86-64 ELF ET_EXEC
// images directly (no assembler, linker, or libc dependency). This is an
// experiment in a low-baggage self-hosting path: a few thousand lines of C
// instead of porting GCC/Clang.

#include "tinycc_rt.h"
#include "tinycc.h"

typedef struct arena_chunk {
    struct arena_chunk *next;
    size_t used;
    size_t cap;
    uint8_t data[0];
} arena_chunk_t;

typedef struct cc cc_t;

typedef struct macro {
    char *name;
    char *body;
    char *params[8];
    int nparams;
    int is_func;
    int is_variadic;
    struct macro *next;
} macro_t;

typedef struct once_file {
    char *name;
    struct once_file *next;
} once_file_t;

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
    TY_STRUCT,
    TY_FUNC,
} type_kind_t;

typedef struct member {
    char *name;
    struct type *ty;
    int offset;
    int bit_width;
    int bit_offset;
    struct member *next;
} member_t;

typedef struct type {
    type_kind_t kind;
    size_t size;
    size_t align;
    struct type *base;
    int array_len; // -1 = incomplete
    member_t *members;
    int is_union;
    int is_unsigned;
    int is_bool;
    int is_packed;
    int is_cap;      // __cap capability handle type
    int is_atomic;   // _Atomic qualified type
    int addr_space;  // 0 generic, 1 __user, 2 __kernel, 3 __shared, 4 __dma, 5 __mmio, 256 GS/TLS
} type_t;

typedef struct type_qual {
    int is_cap;
    int is_atomic;
    int addr_space;
} type_qual_t;

typedef struct attr_info {
    int packed;
    int weak;
    int visibility; // 0 default, 1 internal, 2 hidden, 3 protected
    int naked;
    int interrupt;
    int must_check;
    int aligned;
    char section[64];
    int is_export;
    char export_name[64];
    int is_entry;
    int addr_space;
} attr_info_t;

static type_t ty_void_s = {TY_VOID, 0, 1, NULL, 0, NULL, 0, 0, 0, 0, 0, 0, 0};
static type_t ty_char_s = {TY_CHAR, 1, 1, NULL, 0, NULL, 0, 0, 0, 0, 0, 0, 0};
static type_t ty_int_s = {TY_INT, 4, 4, NULL, 0, NULL, 0, 0, 0, 0, 0, 0, 0};
static type_t ty_long_s = {TY_LONG, 8, 8, NULL, 0, NULL, 0, 0, 0, 0, 0, 0, 0};
static type_t ty_uchar_s = {TY_CHAR, 1, 1, NULL, 0, NULL, 0, 1, 0, 0, 0, 0, 0};
static type_t ty_uint_s = {TY_INT, 4, 4, NULL, 0, NULL, 0, 1, 0, 0, 0, 0, 0};
static type_t ty_ulong_s = {TY_LONG, 8, 8, NULL, 0, NULL, 0, 1, 0, 0, 0, 0, 0};
static type_t ty_short_s = {TY_INT, 2, 2, NULL, 0, NULL, 0, 0, 0, 0, 0, 0, 0};
static type_t ty_ushort_s = {TY_INT, 2, 2, NULL, 0, NULL, 0, 1, 0, 0, 0, 0, 0};
static type_t ty_bool_s = {TY_CHAR, 1, 1, NULL, 0, NULL, 0, 1, 1, 0, 0, 0, 0};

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
    ND_ICALL,
    ND_SYSCALL,
    ND_INTRIN,
    ND_COND,
    ND_PREINC,
    ND_PREDEC,
    ND_POSTINC,
    ND_POSTDEC,
    ND_COMMA,
    ND_MEMBER,
    ND_SWITCH,
    ND_CASE,
    ND_LABEL,
    ND_GOTO,
    ND_BLOCK,
    ND_EXPR_STMT,
    ND_IF,
    ND_WHILE,
    ND_DO_WHILE,
    ND_FOR,
    ND_RETURN,
    ND_BREAK,
    ND_CONTINUE,
    ND_VARDECL,
    ND_NULL_STMT,
} node_kind_t;

typedef enum {
    INTRIN_OUTB,
    INTRIN_INB,
    INTRIN_OUTW,
    INTRIN_INW,
    INTRIN_OUTL,
    INTRIN_INL,
    INTRIN_WRMSR,
    INTRIN_RDMSR,
    INTRIN_HALT,
    INTRIN_CLI,
    INTRIN_STI,
    INTRIN_PAUSE,
    INTRIN_POPCNT64,
    INTRIN_POPCNT32,
    INTRIN_SYNC_LOCK_TEST_AND_SET,
    INTRIN_SYNC_LOCK_RELEASE,
    INTRIN_SYNC_SYNCHRONIZE,
    INTRIN_SYNC_BOOL_CAS,
    INTRIN_SYNC_VAL_CAS,
    INTRIN_ATOMIC_LOAD_N,
    INTRIN_ATOMIC_STORE_N,
    INTRIN_ATOMIC_EXCHANGE_N,
    INTRIN_ATOMIC_FETCH_ADD,
    INTRIN_ATOMIC_FETCH_SUB,
    INTRIN_ATOMIC_FETCH_AND,
    INTRIN_ATOMIC_FETCH_OR,
    INTRIN_ATOMIC_FETCH_XOR,
    INTRIN_ATOMIC_ADD_FETCH,
    INTRIN_ATOMIC_SUB_FETCH,
    INTRIN_ATOMIC_CMPXCHG_N,
    INTRIN_ATOMIC_THREAD_FENCE,
    INTRIN_ATOMIC_SIGNAL_FENCE,
    INTRIN_BARRIER,
    INTRIN_MMIO_READ8,
    INTRIN_MMIO_READ16,
    INTRIN_MMIO_READ32,
    INTRIN_MMIO_READ64,
    INTRIN_MMIO_WRITE8,
    INTRIN_MMIO_WRITE16,
    INTRIN_MMIO_WRITE32,
    INTRIN_MMIO_WRITE64,
    INTRIN_ADDRSPACE_RAW,
} intrinsic_t;

struct node {
    node_kind_t kind;
    type_t *ty;
    int line;

    int64_t ival;
    int str_id;
    int op; // assignment/compound op token
    char *label_name;
    int bit_width;
    int bit_offset;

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

typedef struct ginit {
    int off;
    int kind; // 1 const, 2 string addr, 3 string bytes, 4 func addr, 5 bitfield
    int size;
    int64_t val;
    int str_id;
    int bit_width;
    int bit_offset;
    struct ginit *next;
} ginit_t;

struct symbol {
    char *name;
    type_t *ty;
    bool is_local;
    bool is_func;
    bool defined;
    int offset;      // local: positive distance below rbp
    int gid;         // index into globals[] (for globals)
    int fid;         // index into funcs[] (for functions)
    int data_off;    // global data/bss offset
    int in_bss;      // 1 when placed in .bss
    int init_kind;   // 0 none, 1 const, 2 string addr, 3 string bytes
    int64_t init_val;
    int init_str;
    ginit_t *ginit;
    ginit_t *ginit_tail;
    // Kernel/module attributes and metadata.
    int is_weak;
    int visibility;
    int naked;
    int interrupt;
    int must_check;
    int is_export;
    int is_entry;
    int aligned;
    int is_percore;
    char section[64];
    char export_name[64];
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
    symbol_t *params[16];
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

typedef struct typedef_entry {
    char *name;
    type_t *ty;
    struct typedef_entry *next;
} typedef_entry_t;

typedef struct enum_entry {
    char *name;
    int64_t val;
    struct enum_entry *next;
} enum_entry_t;

typedef struct struct_tag {
    char *name;
    type_t *ty;
    struct struct_tag *next;
} struct_tag_t;

struct cc {
    const char *src;
    size_t src_len;
    char *preprocessed;
    macro_t *macros;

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

    struct typedef_entry *typedefs;
    struct enum_entry *enums;
    struct struct_tag *struct_tags;
    int switch_depth;
    int static_counter;

    struct { char *name; int id; } fn_labels[64];
    int fn_label_count;

    tinycc_include_fn include_fn;
    void *include_ctx;
    once_file_t *once_files;

    // codegen state
    int epilogue_label;
    int break_labels[64];
    int cont_labels[64];
    int break_sp;
    int cont_sp;
    int stack_depth; // bytes pushed below the aligned function frame

    attr_info_t pending_attr;
    size_t percore_cursor;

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

// Return a qualified copy of a type; shared singleton types are never mutated.
static type_t *apply_type_qual(cc_t *cc, type_t *t, type_qual_t *q)
{
    if (t == NULL || q == NULL)
        return t;
    if (!q->is_cap && !q->is_atomic && q->addr_space == 0)
        return t;
    type_t *nt = (type_t *)arena_alloc(cc, sizeof(type_t));
    if (nt == NULL)
        return t;
    *nt = *t;
    if (q->is_cap)
        nt->is_cap = 1;
    if (q->is_atomic)
        nt->is_atomic = 1;
    if (q->addr_space)
        nt->addr_space = q->addr_space;
    return nt;
}

static type_t *array_of(cc_t *cc, type_t *base, int len)
{
    size_t sz = (len < 0) ? 0 : base->size * (size_t)len;
    type_t *t = new_type(cc, TY_ARRAY, sz, base->align, base, len);
    if (t != NULL) {
        t->addr_space = base->addr_space;
        t->is_atomic = base->is_atomic;
    }
    return t;
}

static type_t *decay_type(cc_t *cc, type_t *t)
{
    if (t != NULL && t->kind == TY_ARRAY) {
        type_t *base = t->base;
        if (t->addr_space != 0 && base != NULL && base->addr_space == 0) {
            type_t *nb = (type_t *)arena_alloc(cc, sizeof(type_t));
            if (nb != NULL) {
                *nb = *base;
                nb->addr_space = t->addr_space;
                base = nb;
            }
        }
        return ptr_to(cc, base);
    }
    return t;
}

static member_t *find_member(type_t *ty, const char *name);

static bool is_ptrish(type_t *t)
{
    return t != NULL && (t->kind == TY_PTR || t->kind == TY_ARRAY);
}

static bool is_intish(type_t *t)
{
    return t != NULL && (t->kind == TY_CHAR || t->kind == TY_INT || t->kind == TY_LONG);
}

static bool types_compatible(type_t *a, type_t *b)
{
    if (a == NULL || b == NULL)
        return false;
    if (a == b)
        return true;
    if (a->kind != b->kind)
        return false;
    if (a->kind == TY_PTR || a->kind == TY_ARRAY)
        return types_compatible(a->base, b->base);
    if (a->kind == TY_STRUCT)
        return false;
    return a->size == b->size && a->is_unsigned == b->is_unsigned &&
           a->is_cap == b->is_cap && a->addr_space == b->addr_space &&
           a->is_atomic == b->is_atomic;
}

static size_t align_up(size_t v, size_t a)
{
    if (a == 0)
        a = 1;
    return (v + a - 1) & ~(a - 1);
}

static bool type_is_cap(type_t *t)
{
    return t != NULL && t->is_cap;
}

// Capability handles do not implicitly convert to/from integers/pointers.
// Explicit casts are the escape hatch (e.g. (ipc_cap_t)0).
static int cap_type_mismatch(type_t *to, type_t *from)
{
    if (to == NULL || from == NULL)
        return 0;
    if (type_is_cap(to) != type_is_cap(from))
        return 1;
    if ((to->kind == TY_PTR || to->kind == TY_ARRAY) &&
        (from->kind == TY_PTR || from->kind == TY_ARRAY))
        return cap_type_mismatch(to->base, from->base);
    return 0;
}

static bool is_ptrish(type_t *t);

// Return the first non-zero address space anywhere in a type's pointer chain.
// This catches multi-level pointers such as __user int **, not just the
// immediate pointee.
static int type_chain_addr_space(type_t *t)
{
    while (t != NULL) {
        if (t->addr_space != 0)
            return t->addr_space;
        if (t->kind != TY_PTR && t->kind != TY_ARRAY)
            break;
        t = t->base;
    }
    return 0;
}

static int addr_space_mismatch_depth(type_t *to, type_t *from, int ptr_depth)
{
    if (to == NULL || from == NULL)
        return 0;
    bool tp = is_ptrish(to), fp = is_ptrish(from);
    if (tp && fp)
        return addr_space_mismatch_depth(to->base, from->base, ptr_depth + 1);
    if (tp || fp) {
        type_t *p = tp ? to : from;
        // Converting a pointer to/from an integer (or scalar) is only safe
        // when the pointer has no non-generic address space.
        return type_chain_addr_space(p) != 0;
    }
    // Address-space qualifiers on pointer targets describe the pointed-to
    // object; scalar values loaded from such a location are ordinary values.
    if (ptr_depth == 0)
        return 0;
    return to->addr_space != from->addr_space;
}

static int addr_space_mismatch(type_t *to, type_t *from)
{
    return addr_space_mismatch_depth(to, from, 0);
}

static int ptr_base_addr_space(type_t *t)
{
    if (t == NULL || (t->kind != TY_PTR && t->kind != TY_ARRAY) ||
        t->base == NULL)
        return 0;
    return type_chain_addr_space(t->base);
}

static void check_cap_conv(cc_t *cc, type_t *to, type_t *from, int line,
                           const char *what)
{
    if (to == NULL || from == NULL)
        return;
    int cm = cap_type_mismatch(to, from);
    int am = addr_space_mismatch(to, from);
    if (!cm && !am)
        return;
    if (cm) {
        if (what != NULL)
            cc_error(cc, line, what);
        else
            cc_error(cc, line, "implicit capability conversion");
    } else {
        cc_error(cc, line, "implicit conversion between address spaces");
    }
}

static bool type_is_user_pointer(type_t *t)
{
    if (t == NULL)
        return false;
    if ((t->kind == TY_PTR || t->kind == TY_ARRAY) && t->base != NULL)
        return t->base->addr_space == 1;
    return false;
}

static void check_deref_allowed(cc_t *cc, type_t *t, int line)
{
    if (type_is_user_pointer(t))
        cc_error(cc, line, "cannot dereference __user pointer directly");
}

// ---------------------------------------------------------------------------
// Minimal preprocessor: object-like #define / #undef
// ---------------------------------------------------------------------------

static int is_ident_start(int c);
static int is_ident_char(int c);

typedef struct {
    char *buf;
    size_t len;
    size_t cap;
} sbuf_t;

static int sb_reserve(sbuf_t *sb, size_t extra)
{
    if (sb->len + extra + 1 <= sb->cap)
        return 0;
    size_t ncap = sb->cap ? sb->cap * 2 : 256;
    while (ncap < sb->len + extra + 1)
        ncap *= 2;
    char *nb = (char *)realloc(sb->buf, ncap);
    if (nb == NULL)
        return -1;
    sb->buf = nb;
    sb->cap = ncap;
    return 0;
}

static int sb_putn(sbuf_t *sb, const char *s, size_t n)
{
    if (sb_reserve(sb, n) != 0)
        return -1;
    for (size_t i = 0; i < n; i++)
        sb->buf[sb->len++] = s[i];
    sb->buf[sb->len] = 0;
    return 0;
}

static int sb_putc(sbuf_t *sb, char c)
{
    return sb_putn(sb, &c, 1);
}

static macro_t *find_macro(cc_t *cc, const char *name)
{
    for (macro_t *m = cc->macros; m != NULL; m = m->next)
        if (strcmp(m->name, name) == 0)
            return m;
    return NULL;
}

static macro_t *get_macro_slot(cc_t *cc, const char *name)
{
    macro_t *m = find_macro(cc, name);
    if (m == NULL) {
        m = (macro_t *)arena_alloc(cc, sizeof(macro_t));
        if (m == NULL) return NULL;
        m->name = arena_strndup(cc, name, (int)strlen(name));
        if (m->name == NULL) return NULL;
        m->next = cc->macros;
        cc->macros = m;
    }
    return m;
}

static int define_macro(cc_t *cc, const char *name, const char *body, int line)
{
    macro_t *m = get_macro_slot(cc, name);
    if (m == NULL) return -1;
    m->body = arena_strndup(cc, body, (int)strlen(body));
    if (m->body == NULL) return -1;
    m->is_func = 0;
    m->is_variadic = 0;
    m->nparams = 0;
    (void)line;
    return 0;
}

static int define_func_macro(cc_t *cc, const char *name, char params[][64],
                             int nparams, int is_variadic, const char *body, int line)
{
    macro_t *m = get_macro_slot(cc, name);
    if (m == NULL) return -1;
    m->body = arena_strndup(cc, body, (int)strlen(body));
    if (m->body == NULL) return -1;
    m->is_func = 1;
    m->is_variadic = is_variadic;
    m->nparams = nparams;
    for (int i = 0; i < nparams; i++) {
        m->params[i] = arena_strndup(cc, params[i], (int)strlen(params[i]));
        if (m->params[i] == NULL) return -1;
    }
    (void)line;
    return 0;
}

static int undef_macro(cc_t *cc, const char *name)
{
    macro_t **pp = &cc->macros;
    while (*pp != NULL) {
        if (strcmp((*pp)->name, name) == 0) {
            *pp = (*pp)->next;
            return 0;
        }
        pp = &(*pp)->next;
    }
    return 0;
}

static int expand_text(cc_t *cc, sbuf_t *sb, const char *s, size_t n,
                       int depth, int *block_comment, int line,
                       const char *filename)
{
    if (depth > 16) {
        cc_error(cc, 0, "macro expansion too deep");
        return -1;
    }
    size_t i = 0;
    while (i < n) {
        if (*block_comment) {
            if (s[i] == '*' && i + 1 < n && s[i + 1] == '/') {
                if (sb_putn(sb, "*/", 2) != 0) return -1;
                i += 2;
                *block_comment = 0;
            } else {
                if (sb_putc(sb, s[i]) != 0) return -1;
                i++;
            }
            continue;
        }
        if (s[i] == '/' && i + 1 < n && s[i + 1] == '/') {
            return sb_putn(sb, s + i, n - i);
        }
        if (s[i] == '/' && i + 1 < n && s[i + 1] == '*') {
            if (sb_putn(sb, "/*", 2) != 0) return -1;
            i += 2;
            *block_comment = 1;
            continue;
        }
        if (s[i] == '"' || s[i] == '\'') {
            char quote = s[i];
            if (sb_putc(sb, s[i++]) != 0) return -1;
            while (i < n) {
                char c = s[i++];
                if (sb_putc(sb, c) != 0) return -1;
                if (c == '\\' && i < n) {
                    if (sb_putc(sb, s[i++]) != 0) return -1;
                } else if (c == quote) {
                    break;
                }
            }
            continue;
        }
        if (is_ident_start((unsigned char)s[i])) {
            size_t start = i;
            while (i < n && is_ident_char((unsigned char)s[i])) i++;
            char name[128];
            size_t nl = i - start;
            if (nl > 127) nl = 127;
            for (size_t j = 0; j < nl; j++) name[j] = s[start + j];
            name[nl] = 0;
            if (strcmp(name, "__LINE__") == 0) {
                char nb[24];
                int v = line < 0 ? 0 : line;
                char rev[24];
                int rl = 0;
                if (v == 0) rev[rl++] = '0';
                while (v > 0 && rl < 23) { rev[rl++] = (char)('0' + v % 10); v /= 10; }
                int pos = 0;
                while (rl > 0) nb[pos++] = rev[--rl];
                if (sb_putn(sb, nb, (size_t)pos) != 0) return -1;
                continue;
            }
            if (strcmp(name, "__FILE__") == 0) {
                if (sb_putc(sb, '"') != 0) return -1;
                if (filename != NULL) {
                    for (const char *fp = filename; *fp != 0; fp++) {
                        if (*fp == '\\' || *fp == '"') {
                            if (sb_putc(sb, '\\') != 0) return -1;
                        }
                        if (sb_putc(sb, *fp) != 0) return -1;
                    }
                }
                if (sb_putc(sb, '"') != 0) return -1;
                continue;
            }
            macro_t *m = find_macro(cc, name);
            if (m != NULL && m->is_func) {
                size_t j = i;
                while (j < n && (s[j] == ' ' || s[j] == '\t')) j++;
                if (j >= n || s[j] != '(') {
                    if (sb_putn(sb, s + start, i - start) != 0) return -1;
                    continue;
                }
                j++; // '('
                const char *astart[16];
                const char *aend[16];
                int nargs = 0;
                bool saw_any = false;
                int paren = 1;
                const char *arg_s = s + j;
                while (j < n) {
                    char c = s[j];
                    if (c == '"' || c == '\'') {
                        char q = c;
                        j++;
                        while (j < n) {
                            if (s[j] == '\\' && j + 1 < n) { j += 2; continue; }
                            if (s[j] == q) { j++; break; }
                            j++;
                        }
                        saw_any = true;
                        continue;
                    }
                    if (c == '(') {
                        paren++;
                        saw_any = true;
                        j++;
                        continue;
                    }
                    if (c == ')') {
                        paren--;
                        if (paren == 0) {
                            const char *ae = s + j;
                            while (ae > arg_s && (ae[-1] == ' ' || ae[-1] == '\t')) ae--;
                            if (nargs < 16) {
                                const char *as = arg_s;
                                while (as < ae && (*as == ' ' || *as == '\t')) as++;
                                astart[nargs] = as; aend[nargs] = ae; nargs++;
                            }
                            j++;
                            break;
                        }
                        j++;
                        continue;
                    }
                    if (c == ',' && paren == 1) {
                        const char *ae = s + j;
                        while (ae > arg_s && (ae[-1] == ' ' || ae[-1] == '\t')) ae--;
                        if (nargs < 16) {
                            const char *as = arg_s;
                            while (as < ae && (*as == ' ' || *as == '\t')) as++;
                            astart[nargs] = as; aend[nargs] = ae; nargs++;
                        } else { cc_error(cc, 0, "too many macro arguments"); return -1; }
                        j++;
                        arg_s = s + j;
                        saw_any = true;
                        continue;
                    }
                    if (c != ' ' && c != '\t')
                        saw_any = true;
                    j++;
                }
                if (paren != 0) {
                    cc_error(cc, 0, "unterminated macro invocation");
                    return -1;
                }
                if (!saw_any && nargs == 1) {
                    astart[0] = aend[0];
                    nargs = 0;
                }
                if (m->is_variadic) {
                    if (nargs < m->nparams) {
                        cc_error(cc, 0, "too few macro arguments");
                        return -1;
                    }
                } else if (nargs != m->nparams) {
                    cc_error(cc, 0, "wrong number of macro arguments");
                    return -1;
                }
                const char *va_s = NULL;
                const char *va_e = NULL;
                if (m->is_variadic && nargs > m->nparams) {
                    va_s = astart[m->nparams];
                    va_e = aend[nargs - 1];
                }
                // Substitute params in the macro body.
                sbuf_t sub;
                memset(&sub, 0, sizeof(sub));
                if (sb_reserve(&sub, 32) != 0) { cc_error(cc, 0, "out of memory"); return -1; }
                sub.buf[0] = 0;
                const char *b = m->body;
                size_t blen = strlen(b), bi = 0;
                while (bi < blen) {
                    if (b[bi] == '"' || b[bi] == '\'') {
                        char q = b[bi];
                        if (sb_putc(&sub, b[bi++]) != 0) { free(sub.buf); return -1; }
                        while (bi < blen) {
                            char c = b[bi++];
                            if (sb_putc(&sub, c) != 0) { free(sub.buf); return -1; }
                            if (c == '\\' && bi < blen) {
                                if (sb_putc(&sub, b[bi++]) != 0) { free(sub.buf); return -1; }
                            } else if (c == q) break;
                        }
                        continue;
                    }
                    if (b[bi] == '#' && bi + 1 < blen && b[bi + 1] == '#') {
                        bi += 2;
                        while (bi < blen && (b[bi] == ' ' || b[bi] == '\t')) bi++;
                        while (sub.len > 0 && (sub.buf[sub.len - 1] == ' ' || sub.buf[sub.len - 1] == '\t'))
                            sub.len--;
                        sub.buf[sub.len] = 0;
                        continue;
                    }
                    if (b[bi] == '#' && !(bi + 1 < blen && b[bi + 1] == '#')) {
                        size_t hi = bi + 1;
                        while (hi < blen && (b[hi] == ' ' || b[hi] == '\t')) hi++;
                        size_t hs = hi;
                        while (hi < blen && is_ident_char((unsigned char)b[hi])) hi++;
                        char hname[64];
                        size_t hn = hi - hs;
                        if (hn > 63) hn = 63;
                        for (size_t k = 0; k < hn; k++) hname[k] = b[hs + k];
                        hname[hn] = 0;
                        int hfound = -1;
                        for (int pi = 0; pi < m->nparams; pi++) {
                            if (strcmp(m->params[pi], hname) == 0) { hfound = pi; break; }
                        }
                        if (hfound >= 0) {
                            if (sb_putc(&sub, '"') != 0) { free(sub.buf); return -1; }
                            const char *as = astart[hfound];
                            const char *ae = aend[hfound];
                            for (const char *ap = as; ap < ae; ap++) {
                                if (*ap == '"' || *ap == '\\') {
                                    if (sb_putc(&sub, '\\') != 0) { free(sub.buf); return -1; }
                                }
                                if (sb_putc(&sub, *ap) != 0) { free(sub.buf); return -1; }
                            }
                            if (sb_putc(&sub, '"') != 0) { free(sub.buf); return -1; }
                            bi = hi;
                            continue;
                        }
                    }
                    if (is_ident_start((unsigned char)b[bi])) {
                        size_t bs = bi;
                        while (bi < blen && is_ident_char((unsigned char)b[bi])) bi++;
                        char pname[64];
                        size_t pn = bi - bs;
                        if (pn > 63) pn = 63;
                        for (size_t k = 0; k < pn; k++) pname[k] = b[bs + k];
                        pname[pn] = 0;
                        int found = -1;
                        for (int pi = 0; pi < m->nparams; pi++) {
                            if (strcmp(m->params[pi], pname) == 0) { found = pi; break; }
                        }
                        if (found >= 0) {
                            sbuf_t arg_exp;
                            memset(&arg_exp, 0, sizeof(arg_exp));
                            if (expand_text(cc, &arg_exp, astart[found],
                                            (size_t)(aend[found] - astart[found]),
                                            depth + 1, block_comment, line, filename) != 0) {
                                free(arg_exp.buf);
                                free(sub.buf);
                                return -1;
                            }
                            int ar = sb_putn(&sub, arg_exp.buf ? arg_exp.buf : "",
                                             arg_exp.len);
                            free(arg_exp.buf);
                            if (ar != 0) {
                                free(sub.buf); return -1;
                            }
                        } else if (m->is_variadic && strcmp(pname, "__VA_ARGS__") == 0) {
                            if (va_s != NULL && va_e != NULL && va_e > va_s) {
                                if (sb_putn(&sub, va_s, (size_t)(va_e - va_s)) != 0) {
                                    free(sub.buf); return -1;
                                }
                            }
                        } else {
                            if (sb_putn(&sub, b + bs, bi - bs) != 0) { free(sub.buf); return -1; }
                        }
                        continue;
                    }
                    if (sb_putc(&sub, b[bi++]) != 0) { free(sub.buf); return -1; }
                }
                int er = expand_text(cc, sb, sub.buf, sub.len, depth + 1, block_comment, line, filename);
                free(sub.buf);
                if (er != 0) return -1;
                i = j;
                continue;
            } else if (m != NULL) {
                if (expand_text(cc, sb, m->body, strlen(m->body), depth + 1, block_comment, line, filename) != 0)
                    return -1;
            } else {
                if (sb_putn(sb, s + start, i - start) != 0) return -1;
            }
            continue;
        }
        if (sb_putc(sb, s[i]) != 0) return -1;
        i++;
    }
    return 0;
}

typedef struct {
    int parent_active;
    int active;
    int taken;
} pp_cond_t;

static int hex_val(int c);

static int pp_parse_number(const char *s, int64_t *out)
{
    if (s == NULL || *s == 0)
        return 0;
    int neg = 0;
    if (*s == '-') { neg = 1; s++; }
    if (*s == 0) return 0;
    uint64_t v = 0;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        s += 2;
        if (*s == 0) return 0;
        while (*s) {
            int d = hex_val((unsigned char)*s);
            if (d < 0) return 0;
            v = v * 16 + (uint64_t)d;
            s++;
        }
    } else {
        while (*s) {
            if (*s < '0' || *s > '9') return 0;
            v = v * 10 + (uint64_t)(*s - '0');
            s++;
        }
    }
    *out = neg ? -(int64_t)v : (int64_t)v;
    return 1;
}

static int pp_active(pp_cond_t *stack, int sp)
{
    return sp == 0 ? 1 : stack[sp - 1].active;
}

typedef struct {
    cc_t *cc;
    const char *p;
    int depth;
    int err;
} pp_expr_t;

static void pp_ws(pp_expr_t *e)
{
    while (*e->p == ' ' || *e->p == '\t' || *e->p == '\r') e->p++;
}

static int64_t pp_expr_cond(pp_expr_t *e);

static int lex_escape(const char **pp);

static int64_t pp_expr_primary(pp_expr_t *e)
{
    pp_ws(e);
    if (*e->p == '\'') {
        e->p++;
        int v = 0;
        if (*e->p == '\\') {
            e->p++;
            v = lex_escape(&e->p);
        } else if (*e->p != 0) {
            v = (unsigned char)*e->p++;
        }
        if (*e->p != '\'') {
            e->err = 1;
            return 0;
        }
        e->p++;
        return v;
    }
    if (*e->p == '(') {
        e->p++;
        int64_t v = pp_expr_cond(e);
        pp_ws(e);
        if (*e->p != ')') { e->err = 1; return 0; }
        e->p++;
        return v;
    }
    if (*e->p == '!') { e->p++; return !pp_expr_primary(e); }
    if (*e->p == '~') { e->p++; return ~pp_expr_primary(e); }
    if (*e->p == '-') { e->p++; return -pp_expr_primary(e); }
    if (*e->p == '+') { e->p++; return pp_expr_primary(e); }
    if (is_ident_start((unsigned char)*e->p)) {
        char name[128];
        int n = 0;
        while (is_ident_char((unsigned char)*e->p) && n < 127)
            name[n++] = *e->p++;
        name[n] = 0;
        if (strcmp(name, "defined") == 0) {
            pp_ws(e);
            int paren = 0;
            if (*e->p == '(') { paren = 1; e->p++; pp_ws(e); }
            char dn[128];
            int dn_len = 0;
            while (is_ident_char((unsigned char)*e->p) && dn_len < 127)
                dn[dn_len++] = *e->p++;
            dn[dn_len] = 0;
            pp_ws(e);
            if (paren) {
                if (*e->p != ')') { e->err = 1; return 0; }
                e->p++;
            }
            return find_macro(e->cc, dn) != NULL ? 1 : 0;
        }
        macro_t *m = find_macro(e->cc, name);
        if (m != NULL && e->depth < 16) {
            pp_expr_t sub;
            sub.cc = e->cc;
            sub.p = m->body;
            sub.depth = e->depth + 1;
            sub.err = 0;
            int64_t v = pp_expr_cond(&sub);
            if (sub.err || *sub.p != 0)
                v = 1; // unknown macro body: treat as defined/true
            return v;
        }
        return 0;
    }
    if (*e->p >= '0' && *e->p <= '9') {
        char num[64];
        int n = 0;
        while ((*e->p == 'x' || *e->p == 'X' || (*e->p >= '0' && *e->p <= '9') ||
                (*e->p >= 'a' && *e->p <= 'f') || (*e->p >= 'A' && *e->p <= 'F')) &&
               n < 63)
            num[n++] = *e->p++;
        num[n] = 0;
        int64_t v = 0;
        if (!pp_parse_number(num, &v)) { e->err = 1; return 0; }
        return v;
    }
    e->err = 1;
    return 0;
}

static int64_t pp_expr_mul(pp_expr_t *e)
{
    int64_t v = pp_expr_primary(e);
    for (;;) {
        pp_ws(e);
        if (*e->p == '*') { e->p++; v *= pp_expr_primary(e); }
        else if (*e->p == '/') { e->p++; int64_t r = pp_expr_primary(e); if (r == 0) { e->err = 1; return 0; } v /= r; }
        else if (*e->p == '%') { e->p++; int64_t r = pp_expr_primary(e); if (r == 0) { e->err = 1; return 0; } v %= r; }
        else break;
    }
    return v;
}

static int64_t pp_expr_add(pp_expr_t *e)
{
    int64_t v = pp_expr_mul(e);
    for (;;) {
        pp_ws(e);
        if (*e->p == '+') { e->p++; v += pp_expr_mul(e); }
        else if (*e->p == '-') { e->p++; v -= pp_expr_mul(e); }
        else break;
    }
    return v;
}

static int64_t pp_expr_shift(pp_expr_t *e)
{
    int64_t v = pp_expr_add(e);
    for (;;) {
        pp_ws(e);
        if (e->p[0] == '<' && e->p[1] == '<') { e->p += 2; v <<= (pp_expr_add(e) & 63); }
        else if (e->p[0] == '>' && e->p[1] == '>') { e->p += 2; v >>= (pp_expr_add(e) & 63); }
        else break;
    }
    return v;
}

static int64_t pp_expr_rel(pp_expr_t *e)
{
    int64_t v = pp_expr_shift(e);
    for (;;) {
        pp_ws(e);
        if (e->p[0] == '<' && e->p[1] == '=') { e->p += 2; v = v <= pp_expr_shift(e); }
        else if (e->p[0] == '>' && e->p[1] == '=') { e->p += 2; v = v >= pp_expr_shift(e); }
        else if (e->p[0] == '<' && e->p[1] != '<') { e->p++; v = v < pp_expr_shift(e); }
        else if (e->p[0] == '>' && e->p[1] != '>') { e->p++; v = v > pp_expr_shift(e); }
        else break;
    }
    return v;
}

static int64_t pp_expr_eq(pp_expr_t *e)
{
    int64_t v = pp_expr_rel(e);
    for (;;) {
        pp_ws(e);
        if (e->p[0] == '=' && e->p[1] == '=') { e->p += 2; v = v == pp_expr_rel(e); }
        else if (e->p[0] == '!' && e->p[1] == '=') { e->p += 2; v = v != pp_expr_rel(e); }
        else break;
    }
    return v;
}

static int64_t pp_expr_bitand(pp_expr_t *e)
{
    int64_t v = pp_expr_eq(e);
    for (;;) {
        pp_ws(e);
        if (e->p[0] == '&' && e->p[1] != '&') { e->p++; v &= pp_expr_eq(e); }
        else break;
    }
    return v;
}

static int64_t pp_expr_bitxor(pp_expr_t *e)
{
    int64_t v = pp_expr_bitand(e);
    for (;;) {
        pp_ws(e);
        if (*e->p == '^') { e->p++; v ^= pp_expr_bitand(e); }
        else break;
    }
    return v;
}

static int64_t pp_expr_bitor(pp_expr_t *e)
{
    int64_t v = pp_expr_bitxor(e);
    for (;;) {
        pp_ws(e);
        if (e->p[0] == '|' && e->p[1] != '|') { e->p++; v |= pp_expr_bitxor(e); }
        else break;
    }
    return v;
}

static int64_t pp_expr_logand(pp_expr_t *e)
{
    int64_t v = pp_expr_bitor(e);
    for (;;) {
        pp_ws(e);
        if (e->p[0] == '&' && e->p[1] == '&') { e->p += 2; int64_t r = pp_expr_bitor(e); v = (v != 0) && (r != 0); }
        else break;
    }
    return v;
}

static int64_t pp_expr_logor(pp_expr_t *e)
{
    int64_t v = pp_expr_logand(e);
    for (;;) {
        pp_ws(e);
        if (e->p[0] == '|' && e->p[1] == '|') { e->p += 2; int64_t r = pp_expr_logand(e); v = (v != 0) || (r != 0); }
        else break;
    }
    return v;
}

static int64_t pp_expr_cond(pp_expr_t *e)
{
    int64_t c = pp_expr_logor(e);
    pp_ws(e);
    if (*e->p == '?') {
        e->p++;
        int64_t t = pp_expr_cond(e);
        pp_ws(e);
        if (*e->p != ':') { e->err = 1; return 0; }
        e->p++;
        int64_t f = pp_expr_cond(e);
        return c ? t : f;
    }
    return c;
}

static int pp_eval_expr(cc_t *cc, const char *s, int64_t *out)
{
    pp_expr_t e;
    e.cc = cc;
    e.p = s;
    e.depth = 0;
    e.err = 0;
    int64_t v = pp_expr_cond(&e);
    pp_ws(&e);
    if (e.err || *e.p != 0)
        return -1;
    *out = v;
    return 0;
}

static int is_once_file(cc_t *cc, const char *name)
{
    for (once_file_t *f = cc->once_files; f != NULL; f = f->next)
        if (strcmp(f->name, name) == 0)
            return 1;
    return 0;
}

static void mark_once_file(cc_t *cc, const char *name)
{
    if (is_once_file(cc, name))
        return;
    once_file_t *f = (once_file_t *)arena_alloc(cc, sizeof(once_file_t));
    if (f == NULL)
        return;
    f->name = arena_strndup(cc, name, (int)strlen(name));
    f->next = cc->once_files;
    cc->once_files = f;
}

static char *splice_text(const char *src, size_t len, size_t *out_len)
{
    char *spliced = (char *)malloc(len + 1);
    if (spliced == NULL)
        return NULL;
    size_t slen = 0;
    for (size_t si = 0; si < len; si++) {
        if (src[si] == '\\') {
            if (si + 1 < len && src[si + 1] == '\n') {
                si++;
                continue;
            }
            if (si + 2 < len && src[si + 1] == '\r' && src[si + 2] == '\n') {
                si += 2;
                continue;
            }
        }
        spliced[slen++] = src[si];
    }
    spliced[slen] = 0;
    *out_len = slen;
    return spliced;
}

static int preprocess_into(cc_t *cc, sbuf_t *out, const char *src, size_t len,
                           pp_cond_t *cond_stack, int *cond_sp,
                           int *block_comment, int *line_no, int depth,
                           const char *filename)
{
    const char *p = src;
    const char *end = src + len;
    while (p < end) {
        (*line_no)++;
        const char *line = p;
        while (p < end && *p != '\n') p++;
        const char *line_end = p;
        bool has_nl = (p < end && *p == '\n');
        if (has_nl) p++;

        const char *q = line;
        while (q < line_end && (*q == ' ' || *q == '\t')) q++;
        if (q < line_end && *q == '#' && !(*block_comment)) {
            q++;
            while (q < line_end && (*q == ' ' || *q == '\t')) q++;
            // Conditional directives are always processed (even when inactive).
            if (q + 5 <= line_end && strncmp(q, "ifdef", 5) == 0 &&
                (q + 5 == line_end || q[5] == ' ' || q[5] == '\t')) {
                q += 5;
                while (q < line_end && (*q == ' ' || *q == '\t')) q++;
                const char *ns = q;
                while (q < line_end && is_ident_char((unsigned char)*q)) q++;
                char name[128];
                int nl = (int)(q - ns) < 127 ? (int)(q - ns) : 127;
                for (int i = 0; i < nl; i++) name[i] = ns[i];
                name[nl] = 0;
                int parent = pp_active(cond_stack, (*cond_sp));
                int active = parent && find_macro(cc, name) != NULL;
                if ((*cond_sp) < 32) {
                    cond_stack[(*cond_sp)].parent_active = parent;
                    cond_stack[(*cond_sp)].active = active;
                    cond_stack[(*cond_sp)].taken = active;
                    (*cond_sp)++;
                }
                if (has_nl && sb_putc(out, '\n') != 0) {  cc_error(cc, (*line_no), "out of memory"); return -1; }
                continue;
            }
            if (q + 6 <= line_end && strncmp(q, "ifndef", 6) == 0 &&
                (q + 6 == line_end || q[6] == ' ' || q[6] == '\t')) {
                q += 6;
                while (q < line_end && (*q == ' ' || *q == '\t')) q++;
                const char *ns = q;
                while (q < line_end && is_ident_char((unsigned char)*q)) q++;
                char name[128];
                int nl = (int)(q - ns) < 127 ? (int)(q - ns) : 127;
                for (int i = 0; i < nl; i++) name[i] = ns[i];
                name[nl] = 0;
                int parent = pp_active(cond_stack, (*cond_sp));
                int active = parent && find_macro(cc, name) == NULL;
                if ((*cond_sp) < 32) {
                    cond_stack[(*cond_sp)].parent_active = parent;
                    cond_stack[(*cond_sp)].active = active;
                    cond_stack[(*cond_sp)].taken = active;
                    (*cond_sp)++;
                }
                if (has_nl && sb_putc(out, '\n') != 0) {  cc_error(cc, (*line_no), "out of memory"); return -1; }
                continue;
            }
            if (q + 2 <= line_end && strncmp(q, "if", 2) == 0 &&
                (q + 2 == line_end || q[2] == ' ' || q[2] == '\t')) {
                q += 2;
                while (q < line_end && (*q == ' ' || *q == '\t')) q++;
                const char *vs = q;
                const char *ve = line_end;
                while (ve > vs && (ve[-1] == ' ' || ve[-1] == '\t' || ve[-1] == '\r')) ve--;
                char expr[128];
                int el = (int)(ve - vs) < 127 ? (int)(ve - vs) : 127;
                for (int i = 0; i < el; i++) expr[i] = vs[i];
                expr[el] = 0;
                int64_t val = 0;
                if (pp_eval_expr(cc, expr, &val) != 0) {
                    cc_error(cc, (*line_no), "bad #if expression");
                    
                    return -1;
                }
                int parent = pp_active(cond_stack, (*cond_sp));
                int active = parent && (val != 0);
                if ((*cond_sp) < 32) {
                    cond_stack[(*cond_sp)].parent_active = parent;
                    cond_stack[(*cond_sp)].active = active;
                    cond_stack[(*cond_sp)].taken = active;
                    (*cond_sp)++;
                }
                if (has_nl && sb_putc(out, '\n') != 0) {  cc_error(cc, (*line_no), "out of memory"); return -1; }
                continue;
            }
            if (q + 4 <= line_end && strncmp(q, "elif", 4) == 0 &&
                (q + 4 == line_end || q[4] == ' ' || q[4] == '\t')) {
                if ((*cond_sp) <= 0) {
                    cc_error(cc, (*line_no), "#elif without #if");
                    
                    return -1;
                }
                q += 4;
                while (q < line_end && (*q == ' ' || *q == '\t')) q++;
                const char *vs = q;
                const char *ve = line_end;
                while (ve > vs && (ve[-1] == ' ' || ve[-1] == '\t' || ve[-1] == '\r')) ve--;
                char expr[128];
                int el = (int)(ve - vs) < 127 ? (int)(ve - vs) : 127;
                for (int i = 0; i < el; i++) expr[i] = vs[i];
                expr[el] = 0;
                int64_t val = 0;
                if (pp_eval_expr(cc, expr, &val) != 0) {
                    cc_error(cc, (*line_no), "bad #elif expression");
                    
                    return -1;
                }
                pp_cond_t *top = &cond_stack[(*cond_sp) - 1];
                top->active = top->parent_active && !top->taken && (val != 0);
                if (top->active) top->taken = 1;
                if (has_nl && sb_putc(out, '\n') != 0) {  cc_error(cc, (*line_no), "out of memory"); return -1; }
                continue;
            }
            if (q + 4 <= line_end && strncmp(q, "else", 4) == 0 &&
                (q + 4 == line_end || q[4] == ' ' || q[4] == '\t')) {
                if ((*cond_sp) <= 0) {
                    cc_error(cc, (*line_no), "#else without #if");
                    
                    return -1;
                }
                pp_cond_t *top = &cond_stack[(*cond_sp) - 1];
                top->active = top->parent_active && !top->taken;
                top->taken = 1;
                if (has_nl && sb_putc(out, '\n') != 0) {  cc_error(cc, (*line_no), "out of memory"); return -1; }
                continue;
            }
            if (q + 5 <= line_end && strncmp(q, "endif", 5) == 0 &&
                (q + 5 == line_end || q[5] == ' ' || q[5] == '\t')) {
                if ((*cond_sp) <= 0) {
                    cc_error(cc, (*line_no), "#endif without #if");
                    
                    return -1;
                }
                (*cond_sp)--;
                if (has_nl && sb_putc(out, '\n') != 0) {  cc_error(cc, (*line_no), "out of memory"); return -1; }
                continue;
            }
            if (!pp_active(cond_stack, (*cond_sp))) {
                if (has_nl && sb_putc(out, '\n') != 0) {  cc_error(cc, (*line_no), "out of memory"); return -1; }
                continue;
            }
            if (q + 7 <= line_end && strncmp(q, "include", 7) == 0 &&
                (q + 7 == line_end || q[7] == ' ' || q[7] == '\t')) {
                if (cc->include_fn == NULL) {
                    cc_error(cc, (*line_no), "include resolver not available");
                    return -1;
                }
                q += 7;
                while (q < line_end && (*q == ' ' || *q == '\t')) q++;
                char iname[256];
                int inl = 0;
                int is_angle = 0;
                char close_ch = 0;
                sbuf_t inc_exp;
                memset(&inc_exp, 0, sizeof(inc_exp));
                const char *inc_q = q;
                const char *inc_end = line_end;
                if (q < line_end && *q != '"' && *q != '<') {
                    if (expand_text(cc, &inc_exp, q, (size_t)(line_end - q), 0,
                                    block_comment, (*line_no), filename) != 0) {
                        free(inc_exp.buf);
                        return -1;
                    }
                    inc_q = inc_exp.buf;
                    inc_end = inc_exp.buf + inc_exp.len;
                    while (inc_q < inc_end && (*inc_q == ' ' || *inc_q == '\t')) inc_q++;
                }
                q = inc_q;
                line_end = inc_end;
                if (q < line_end && *q == '"') { close_ch = '"'; q++; }
                else if (q < line_end && *q == '<') { close_ch = '>'; is_angle = 1; q++; }
                else {
                    free(inc_exp.buf);
                    cc_error(cc, (*line_no), "bad #include syntax");
                    return -1;
                }
                while (q < line_end && *q != close_ch) {
                    if (inl < 255) iname[inl++] = *q;
                    q++;
                }
                if (q >= line_end || *q != close_ch) {
                    free(inc_exp.buf);
                    cc_error(cc, (*line_no), "unterminated #include name");
                    return -1;
                }
                iname[inl] = 0;
                free(inc_exp.buf);
                if (depth >= 16) {
                    cc_error(cc, (*line_no), "include nesting too deep");
                    return -1;
                }
                if (is_once_file(cc, iname)) {
                    if (has_nl && sb_putc(out, '\n') != 0) {
                        cc_error(cc, (*line_no), "out of memory");
                        return -1;
                    }
                    continue;
                }
                size_t ilen = 0;
                const char *inc = cc->include_fn(cc->include_ctx, iname, is_angle, &ilen);
                if (inc == NULL) {
                    cc_error(cc, (*line_no), "include file not found");
                    return -1;
                }
                int start_sp = *cond_sp;
                size_t inc_slen = 0;
                char *inc_spliced = splice_text(inc, ilen, &inc_slen);
                if (inc_spliced == NULL) {
                    cc_error(cc, (*line_no), "out of memory");
                    return -1;
                }
                int inc_rc = preprocess_into(cc, out, inc_spliced, inc_slen,
                                             cond_stack, cond_sp, block_comment,
                                             line_no, depth + 1, iname);
                free(inc_spliced);
                if (inc_rc != 0)
                    return -1;
                if (*cond_sp != start_sp) {
                    cc_error(cc, (*line_no), "unterminated conditional in include");
                    return -1;
                }
                if (has_nl && sb_putc(out, '\n') != 0) {
                    cc_error(cc, (*line_no), "out of memory");
                    return -1;
                }
                continue;
            }
            if (q + 4 <= line_end && strncmp(q, "line", 4) == 0 &&
                (q + 4 == line_end || q[4] == ' ' || q[4] == '\t')) {
                const char *lq = q + 4;
                while (lq < line_end && (*lq == ' ' || *lq == '\t')) lq++;
                int64_t lv = 0;
                int ln = 0;
                while (lq + ln < line_end && lq[ln] >= '0' && lq[ln] <= '9' && ln < 9) {
                    lv = lv * 10 + (lq[ln] - '0');
                    ln++;
                }
                if (ln > 0)
                    *line_no = (int)lv - 1;
                if (has_nl && sb_putc(out, '\n') != 0) {
                    cc_error(cc, (*line_no), "out of memory");
                    return -1;
                }
                continue;
            }
            if (q + 5 <= line_end && strncmp(q, "error", 5) == 0 &&
                (q + 5 == line_end || q[5] == ' ' || q[5] == '\t')) {
                cc_error(cc, (*line_no), "preprocessor #error");
                
                return -1;
            }
            if (q + 7 <= line_end && strncmp(q, "warning", 7) == 0 &&
                (q + 7 == line_end || q[7] == ' ' || q[7] == '\t')) {
                if (has_nl && sb_putc(out, '\n') != 0) {  cc_error(cc, (*line_no), "out of memory"); return -1; }
                continue;
            }
            if (q + 6 <= line_end && strncmp(q, "pragma", 6) == 0 &&
                (q + 6 == line_end || q[6] == ' ' || q[6] == '\t')) {
                const char *pq = q + 6;
                while (pq < line_end && (*pq == ' ' || *pq == '\t')) pq++;
                if (pq + 4 <= line_end && strncmp(pq, "once", 4) == 0 &&
                    (pq + 4 == line_end || pq[4] == ' ' || pq[4] == '\t' ||
                     pq[4] == '\r') && filename != NULL) {
                    mark_once_file(cc, filename);
                }
                if (has_nl && sb_putc(out, '\n') != 0) { cc_error(cc, (*line_no), "out of memory"); return -1; }
                continue;
            }
            if (q + 6 <= line_end && strncmp(q, "define", 6) == 0 &&
                (q + 6 == line_end || q[6] == ' ' || q[6] == '\t')) {
                q += 6;
                while (q < line_end && (*q == ' ' || *q == '\t')) q++;
                const char *ns = q;
                while (q < line_end && is_ident_char((unsigned char)*q)) q++;
                if (q == ns) {
                    cc_error(cc, (*line_no), "bad #define");
                    
                    return -1;
                }
                char name[128];
                int nl = (int)(q - ns) < 127 ? (int)(q - ns) : 127;
                for (int i = 0; i < nl; i++) name[i] = ns[i];
                name[nl] = 0;
                char params[8][64];
                int nparams = 0;
                bool is_func_macro = false;
                bool is_variadic = false;
                if (q < line_end && *q == '(') {
                    is_func_macro = true;
                    q++;
                    for (;;) {
                        while (q < line_end && (*q == ' ' || *q == '\t')) q++;
                        if (q < line_end && *q == ')') { q++; break; }
                        if (q + 3 <= line_end && strncmp(q, "...", 3) == 0) {
                            is_variadic = true;
                            q += 3;
                            while (q < line_end && (*q == ' ' || *q == '\t')) q++;
                            if (q < line_end && *q == ')') { q++; break; }
                            cc_error(cc, (*line_no), "bad variadic macro parameter list");
                            return -1;
                        }
                        const char *ps = q;
                        while (q < line_end && is_ident_char((unsigned char)*q)) q++;
                        if (q == ps || nparams >= 8) {
                            cc_error(cc, (*line_no), "bad macro parameter list");
                            
                            return -1;
                        }
                        int pl = (int)(q - ps) < 63 ? (int)(q - ps) : 63;
                        for (int i = 0; i < pl; i++) params[nparams][i] = ps[i];
                        params[nparams][pl] = 0;
                        nparams++;
                        while (q < line_end && (*q == ' ' || *q == '\t')) q++;
                        if (q < line_end && *q == ',') { q++; continue; }
                        if (q < line_end && *q == ')') { q++; break; }
                        cc_error(cc, (*line_no), "bad macro parameter list");
                        
                        return -1;
                    }
                }
                while (q < line_end && (*q == ' ' || *q == '\t')) q++;
                const char *bs = q;
                const char *be = line_end;
                while (be > bs && (be[-1] == ' ' || be[-1] == '\t' || be[-1] == '\r')) be--;
                char body[256];
                int bl = (int)(be - bs);
                if (bl > 255) bl = 255;
                for (int i = 0; i < bl; i++) body[i] = bs[i];
                body[bl] = 0;
                int dr = is_func_macro ? define_func_macro(cc, name, params, nparams, is_variadic, body, (*line_no))
                                       : define_macro(cc, name, body, (*line_no));
                if (dr != 0) {
                    
                    return -1;
                }
                if (has_nl && sb_putc(out, '\n') != 0) {  cc_error(cc, (*line_no), "out of memory"); return -1; }
                continue;
            }
            if (q + 5 <= line_end && strncmp(q, "undef", 5) == 0 &&
                (q + 5 == line_end || q[5] == ' ' || q[5] == '\t')) {
                q += 5;
                while (q < line_end && (*q == ' ' || *q == '\t')) q++;
                const char *ns = q;
                while (q < line_end && is_ident_char((unsigned char)*q)) q++;
                char name[128];
                int nl = (int)(q - ns) < 127 ? (int)(q - ns) : 127;
                for (int i = 0; i < nl; i++) name[i] = ns[i];
                name[nl] = 0;
                undef_macro(cc, name);
                if (has_nl && sb_putc(out, '\n') != 0) {  cc_error(cc, (*line_no), "out of memory"); return -1; }
                continue;
            }
            cc_error(cc, (*line_no), "unsupported preprocessor directive");
            
            return -1;
        }
        if (!pp_active(cond_stack, (*cond_sp))) {
            if (has_nl && sb_putc(out, '\n') != 0) {  cc_error(cc, (*line_no), "out of memory"); return -1; }
            continue;
        }
        if (expand_text(cc, out, line, (size_t)(line_end - line), 0, block_comment, (*line_no), filename) != 0) {
            
            return -1;
        }
        if (has_nl) {
            if (sb_putc(out, '\n') != 0) {
                
                cc_error(cc, (*line_no), "out of memory");
                return -1;
            }
        }
    }
    return 0;
}


static int preprocess_source(cc_t *cc)
{
    sbuf_t out;
    memset(&out, 0, sizeof(out));
    if (sb_reserve(&out, 64) != 0) {
        cc_error(cc, 0, "out of memory");
        return -1;
    }
    out.buf[0] = 0;
    pp_cond_t cond_stack[32];
    int cond_sp = 0;
    int block_comment = 0;
    int line_no = 0;
    // Translation phase 2: splice backslash-newline continuations before
    // directive parsing so multi-line macros/declarations work.
    size_t slen = 0;
    char *spliced = splice_text(cc->src, cc->src_len, &slen);
    if (spliced == NULL) {
        free(out.buf);
        cc_error(cc, 0, "out of memory");
        return -1;
    }
    int pp_rc = preprocess_into(cc, &out, spliced, slen, cond_stack, &cond_sp,
                                &block_comment, &line_no, 0, NULL);
    free(spliced);
    if (pp_rc != 0) {
        free(out.buf);
        return -1;
    }
    if (cond_sp != 0) {
        cc_error(cc, line_no, "unterminated #if/#ifdef");
        free(out.buf);
        return -1;
    }
    cc->preprocessed = out.buf;
    cc->src = out.buf;
    cc->src_len = out.len;
    return 0;
}

// ---------------------------------------------------------------------------
// Lexer
// ---------------------------------------------------------------------------

static void tok_push(cc_t *cc, token_t *t)
{
    if (cc->ntoks >= cc->tok_cap) {
        int ncap = cc->tok_cap ? cc->tok_cap * 2 : 256;
        token_t *nt = (token_t *)realloc(cc->toks, (size_t)ncap * sizeof(token_t));
        if (nt == NULL) {
            cc_error(cc, t->line, "out of memory");
            return;
        }
        cc->toks = nt;
        cc->tok_cap = ncap;
    }
    cc->toks[cc->ntoks++] = *t;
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
    else if (c == 'a') out = '\a';
    else if (c == 'b') out = '\b';
    else if (c == 'f') out = '\f';
    else if (c == 'v') out = '\v';
    else if (c == '?') out = '?';
    else if (c >= '0' && c <= '7') {
        int v = c - '0';
        int n = 1;
        while (n < 3 && *p >= '0' && *p <= '7') {
            v = v * 8 + (*p - '0');
            p++;
            n++;
        }
        out = v;
    }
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
        "++", "--", "->", "+=", "-=", "*=", "/=", "%=", "&=", "|=", "^=",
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
            tok_push(cc, &t);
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
            tok_push(cc, &t);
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
            tok_push(cc, &t);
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
            tok_push(cc, &t);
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
                    tok_push(cc, &t);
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
    tok_push(cc, &eof);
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

static type_t *find_typedef(cc_t *cc, const char *name)
{
    for (typedef_entry_t *e = cc->typedefs; e != NULL; e = e->next)
        if (strcmp(e->name, name) == 0)
            return e->ty;
    return NULL;
}

static int add_typedef(cc_t *cc, const char *name, type_t *ty)
{
    typedef_entry_t *e = (typedef_entry_t *)arena_alloc(cc, sizeof(typedef_entry_t));
    if (e == NULL)
        return -1;
    e->name = arena_strndup(cc, name, (int)strlen(name));
    if (e->name == NULL)
        return -1;
    e->ty = ty;
    e->next = cc->typedefs;
    cc->typedefs = e;
    return 0;
}

static bool is_typedef_token(cc_t *cc)
{
    token_t *t = peek(cc);
    if (t->kind != TK_IDENT)
        return false;
    char name[128];
    int n = t->len < 127 ? t->len : 127;
    for (int i = 0; i < n; i++) name[i] = t->start[i];
    name[n] = 0;
    return find_typedef(cc, name) != NULL;
}

static bool is_type_start(cc_t *cc)
{
    return is_kw(cc, "int") || is_kw(cc, "long") || is_kw(cc, "char") ||
           is_kw(cc, "void") || is_kw(cc, "struct") || is_kw(cc, "union") ||
           is_kw(cc, "enum") || is_kw(cc, "unsigned") || is_kw(cc, "signed") ||
           is_kw(cc, "short") || is_kw(cc, "_Bool") || is_kw(cc, "const") || is_kw(cc, "volatile") ||
           is_kw(cc, "static") || is_kw(cc, "extern") || is_kw(cc, "register") ||
           is_kw(cc, "typeof") || is_kw(cc, "__typeof__") || is_kw(cc, "__typeof") ||
           is_kw(cc, "_Alignas") || is_kw(cc, "alignas") ||
           is_kw(cc, "_Atomic") || is_kw(cc, "__cap") ||
           is_kw(cc, "__user") || is_kw(cc, "__kernel") || is_kw(cc, "__shared") ||
           is_kw(cc, "__dma") || is_kw(cc, "__mmio") ||
           is_kw(cc, "__percore") || is_kw(cc, "__thread") ||
           is_kw(cc, "_Thread_local") || is_kw(cc, "__seg_gs") ||
           is_kw(cc, "__attribute__") || is_kw(cc, "__attribute") ||
           is_typedef_token(cc);
}

static type_t *parse_base_type(cc_t *cc);
static type_t *parse_type(cc_t *cc);
static type_t *parse_record_type(cc_t *cc, bool is_union);
static type_t *parse_enum_type(cc_t *cc);
static type_t *parse_declarator(cc_t *cc, type_t *base, char *name_out, int name_cap, int line);
static node_t *parse_assign(cc_t *cc);
static bool eval_const(node_t *n, int64_t *out);

static void attr_copy_token(char *dst, int cap, token_t *t)
{
    if (cap <= 0)
        return;
    if (t->kind == TK_STR && t->str != NULL) {
        int n = t->str_len < (cap - 1) ? t->str_len : (cap - 1);
        for (int i = 0; i < n; i++)
            dst[i] = t->str[i];
        dst[n] = 0;
        return;
    }
    int n = t->len < (cap - 1) ? t->len : (cap - 1);
    for (int i = 0; i < n; i++)
        dst[i] = t->start[i];
    dst[n] = 0;
}

// Parse GNU-style __attribute__((...)) / __declspec(...) and record the
// attributes TinyCC understands. Unknown attributes are skipped gracefully.
static void parse_attributes(cc_t *cc, attr_info_t *a)
{
    while (is_kw(cc, "__attribute__") || is_kw(cc, "__attribute") ||
           is_kw(cc, "__declspec")) {
        int is_declspec = is_kw(cc, "__declspec");
        advance(cc);
        if (!consume_punct(cc, "("))
            continue;
        int depth = 1;
        while (depth > 0 && peek(cc)->kind != TK_EOF) {
            if (is_punct(cc, "(")) { depth++; advance(cc); continue; }
            if (is_punct(cc, ")")) { depth--; advance(cc); continue; }
            if (is_punct(cc, ",")) { advance(cc); continue; }
            token_t *t = peek(cc);
            if (t->kind != TK_IDENT) {
                advance(cc);
                continue;
            }
            char name[64];
            attr_copy_token(name, sizeof(name), t);
            int attr_line = t->line;
            advance(cc);
            char sarg[64];
            sarg[0] = 0;
            int has_num = 0;
            int64_t narg = 0;
            int is_expr_arg = (strcmp(name, "aligned") == 0 ||
                               strcmp(name, "__aligned__") == 0 ||
                               strcmp(name, "address_space") == 0 ||
                               strcmp(name, "__address_space__") == 0);
            if (is_punct(cc, "(")) {
                if (is_expr_arg && !is_declspec) {
                    advance(cc);
                    if (!is_punct(cc, ")")) {
                        node_t *e = parse_assign(cc);
                        if (e != NULL && eval_const(e, &narg))
                            has_num = 1;
                        if (cc->err)
                            return;
                    }
                    if (!expect_punct(cc, ")"))
                        return;
                } else {
                    advance(cc);
                    int adepth = 1;
                    while (adepth > 0 && peek(cc)->kind != TK_EOF) {
                        token_t *at = peek(cc);
                        if (is_punct(cc, "(")) { adepth++; advance(cc); }
                        else if (is_punct(cc, ")")) { adepth--; advance(cc); }
                        else if (at->kind == TK_STR) {
                            if (sarg[0] == 0 && at->str != NULL)
                                attr_copy_token(sarg, sizeof(sarg), at);
                            advance(cc);
                        } else if (at->kind == TK_NUM) {
                            if (!has_num) { narg = at->val; has_num = 1; }
                            advance(cc);
                        } else if (at->kind == TK_IDENT) {
                            if (sarg[0] == 0 && !has_num)
                                attr_copy_token(sarg, sizeof(sarg), at);
                            advance(cc);
                        } else {
                            advance(cc);
                        }
                    }
                }
            }
            if (is_declspec)
                continue;
            if (strcmp(name, "packed") == 0 || strcmp(name, "__packed__") == 0)
                a->packed = 1;
            else if (strcmp(name, "weak") == 0 || strcmp(name, "__weak__") == 0)
                a->weak = 1;
            else if (strcmp(name, "naked") == 0 || strcmp(name, "__naked__") == 0)
                a->naked = 1;
            else if (strcmp(name, "interrupt") == 0 || strcmp(name, "__interrupt__") == 0)
                a->interrupt = 1;
            else if (strcmp(name, "must_check") == 0 ||
                     strcmp(name, "warn_unused_result") == 0 ||
                     strcmp(name, "__warn_unused_result__") == 0)
                a->must_check = 1;
            else if (strcmp(name, "noreturn") == 0 ||
                     strcmp(name, "__noreturn__") == 0) {
                /* accepted; codegen has no optimizer */
            } else if (strcmp(name, "aligned") == 0 || strcmp(name, "__aligned__") == 0) {
                if (has_num) {
                    if (narg <= 0 || narg > 0x7fffffff ||
                        (narg & (narg - 1)) != 0) {
                        cc_error(cc, attr_line, "aligned argument must be a positive power of two");
                        return;
                    }
                    a->aligned = (int)narg;
                }
            } else if (strcmp(name, "visibility") == 0 || strcmp(name, "__visibility__") == 0) {
                if (strcmp(sarg, "hidden") == 0) a->visibility = 2;
                else if (strcmp(sarg, "internal") == 0) a->visibility = 1;
                else if (strcmp(sarg, "protected") == 0) a->visibility = 3;
                else a->visibility = 0;
            } else if (strcmp(name, "section") == 0 || strcmp(name, "__section__") == 0) {
                if (sarg[0] != 0) {
                    int k = 0;
                    while (sarg[k] != 0 && k < 63) { a->section[k] = sarg[k]; k++; }
                    a->section[k] = 0;
                }
            } else if (strcmp(name, "export") == 0 || strcmp(name, "__export__") == 0) {
                a->is_export = 1;
                if (sarg[0] != 0) {
                    int k = 0;
                    while (sarg[k] != 0 && k < 63) { a->export_name[k] = sarg[k]; k++; }
                    a->export_name[k] = 0;
                }
            } else if (strcmp(name, "entry") == 0 || strcmp(name, "__entry__") == 0) {
                a->is_entry = 1;
            } else if (strcmp(name, "address_space") == 0 ||
                       strcmp(name, "__address_space__") == 0) {
                if (has_num)
                    a->addr_space = (int)narg;
            }
        }
    }
}

static void skip_attributes(cc_t *cc)
{
    attr_info_t tmp;
    memset(&tmp, 0, sizeof(tmp));
    parse_attributes(cc, &tmp);
}

static void parse_type_qualifiers(cc_t *cc, type_qual_t *q)
{
    for (;;) {
        parse_attributes(cc, &cc->pending_attr);
        if (cc->pending_attr.addr_space != 0)
            q->addr_space = cc->pending_attr.addr_space;
        if (is_kw(cc, "const") || is_kw(cc, "volatile") || is_kw(cc, "static") ||
            is_kw(cc, "extern") || is_kw(cc, "register") || is_kw(cc, "inline") ||
            is_kw(cc, "restrict") || is_kw(cc, "__restrict") || is_kw(cc, "__restrict__") ||
            is_kw(cc, "__inline") || is_kw(cc, "__inline__") || is_kw(cc, "_Noreturn") ||
            is_kw(cc, "noreturn")) {
            advance(cc);
            continue;
        }
        if (is_kw(cc, "_Atomic")) {
            cc_error(cc, peek(cc)->line,
                     "_Atomic is not supported in Cardinal Kernel C; use __atomic_* intrinsics");
            advance(cc);
            return;
        }
        if (is_kw(cc, "__cap")) {
            advance(cc);
            q->is_cap = 1;
            continue;
        }
        if (is_kw(cc, "__user")) { advance(cc); q->addr_space = 1; continue; }
        if (is_kw(cc, "__kernel")) { advance(cc); q->addr_space = 2; continue; }
        if (is_kw(cc, "__shared")) { advance(cc); q->addr_space = 3; continue; }
        if (is_kw(cc, "__dma")) { advance(cc); q->addr_space = 4; continue; }
        if (is_kw(cc, "__mmio")) { advance(cc); q->addr_space = 5; continue; }
        if (is_kw(cc, "__percore") || is_kw(cc, "__thread") ||
            is_kw(cc, "_Thread_local") || is_kw(cc, "__seg_gs")) {
            advance(cc);
            q->addr_space = 256;
            continue;
        }
        if (is_kw(cc, "__must_check") || is_kw(cc, "__naked") ||
            is_kw(cc, "__weak") || is_kw(cc, "__interrupt")) {
            if (is_kw(cc, "__must_check")) cc->pending_attr.must_check = 1;
            else if (is_kw(cc, "__naked")) cc->pending_attr.naked = 1;
            else if (is_kw(cc, "__weak")) cc->pending_attr.weak = 1;
            else if (is_kw(cc, "__interrupt")) cc->pending_attr.interrupt = 1;
            advance(cc);
            continue;
        }
        if (is_kw(cc, "_Alignas") || is_kw(cc, "alignas")) {
            int aline = peek(cc)->line;
            advance(cc);
            if (consume_punct(cc, "(")) {
                int64_t aval = 0;
                int have = 0;
                if (is_type_start(cc)) {
                    type_t *aty = parse_type(cc);
                    if (aty != NULL) {
                        aval = (int64_t)aty->align;
                        have = 1;
                    }
                } else if (!is_punct(cc, ")")) {
                    node_t *e = parse_assign(cc);
                    if (e != NULL && eval_const(e, &aval))
                        have = 1;
                }
                if (cc->err)
                    return;
                if (!expect_punct(cc, ")"))
                    return;
                if (have) {
                    if (aval <= 0 || aval > 0x7fffffff ||
                        (aval & (aval - 1)) != 0) {
                        cc_error(cc, aline, "_Alignas argument must be a positive power of two");
                        return;
                    }
                    if ((int)aval > cc->pending_attr.aligned)
                        cc->pending_attr.aligned = (int)aval;
                }
            }
            continue;
        }
        break;
    }
}

static void skip_type_qualifiers(cc_t *cc)
{
    type_qual_t q;
    memset(&q, 0, sizeof(q));
    parse_type_qualifiers(cc, &q);
}

static type_t *parse_type(cc_t *cc)
{
    type_qual_t q;
    memset(&q, 0, sizeof(q));
    parse_type_qualifiers(cc, &q);
    type_t *t = NULL;
    if (q.is_atomic && is_punct(cc, "(")) {
        advance(cc);
        t = parse_type(cc);
        if (t == NULL)
            return NULL;
        if (!expect_punct(cc, ")"))
            return NULL;
        t = apply_type_qual(cc, t, &q);
    } else {
        t = parse_base_type(cc);
        if (t == NULL)
            return NULL;
        t = apply_type_qual(cc, t, &q);
    }
    for (;;) {
        type_qual_t pq;
        memset(&pq, 0, sizeof(pq));
        parse_type_qualifiers(cc, &pq);
        if (is_punct(cc, "(") && peek_n(cc, 1)->kind == TK_PUNCT &&
            tok_text_is(peek_n(cc, 1), "*")) {
            int look = 1;
            while (peek_n(cc, look)->kind == TK_PUNCT &&
                   tok_text_is(peek_n(cc, look), "*"))
                look++;
            if (!(peek_n(cc, look)->kind == TK_PUNCT &&
                  tok_text_is(peek_n(cc, look), ")")))
                break;
            advance(cc); // (
            int stars = 0;
            while (consume_punct(cc, "*"))
                stars++;
            if (!expect_punct(cc, ")"))
                return NULL;
            if (!expect_punct(cc, "("))
                return NULL;
            int depth = 1;
            while (depth > 0 && peek(cc)->kind != TK_EOF) {
                if (is_punct(cc, "(")) { depth++; advance(cc); }
                else if (is_punct(cc, ")")) { depth--; advance(cc); }
                else advance(cc);
            }
            if (depth != 0) {
                cc_error(cc, peek(cc)->line, "unterminated function pointer type");
                return NULL;
            }
            type_t *ft = new_type(cc, TY_FUNC, 1, 1, t, 0);
            if (ft == NULL)
                return NULL;
            type_t *ty = ptr_to(cc, ft);
            for (int i = 1; i < stars; i++)
                ty = ptr_to(cc, ty);
            t = apply_type_qual(cc, ty, &pq);
            continue;
        }
        if (!consume_punct(cc, "*")) {
            t = apply_type_qual(cc, t, &pq);
            break;
        }
        if (pq.addr_space != 0) {
            type_qual_t bq;
            memset(&bq, 0, sizeof(bq));
            bq.addr_space = pq.addr_space;
            t = apply_type_qual(cc, t, &bq);
            pq.addr_space = 0;
        }
        t = ptr_to(cc, t);
        t = apply_type_qual(cc, t, &pq);
    }
    return t;
}

static type_t *parse_stars(cc_t *cc, type_t *base)
{
    type_t *t = base;
    for (;;) {
        type_qual_t q;
        memset(&q, 0, sizeof(q));
        parse_type_qualifiers(cc, &q);
        if (!consume_punct(cc, "*")) {
            t = apply_type_qual(cc, t, &q);
            break;
        }
        if (q.addr_space != 0) {
            type_qual_t bq;
            memset(&bq, 0, sizeof(bq));
            bq.addr_space = q.addr_space;
            t = apply_type_qual(cc, t, &bq);
            q.addr_space = 0;
        }
        t = ptr_to(cc, t);
        t = apply_type_qual(cc, t, &q);
    }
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

static symbol_t *declare_local_aligned(cc_t *cc, const char *name, type_t *ty,
                                      int line, size_t req_align)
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
    size_t al = ty->align;
    if (al < 8) al = 8;
    if (req_align > al) al = req_align;
    cc->local_offset = (int)align_up((size_t)cc->local_offset + slot, al);
    sym->offset = cc->local_offset;
    sym->next = cc->scope ? cc->scope->syms : NULL;
    if (cc->scope != NULL)
        cc->scope->syms = sym;
    (void)line;
    return sym;
}

static symbol_t *declare_local(cc_t *cc, const char *name, type_t *ty, int line)
{
    return declare_local_aligned(cc, name, ty, line, 0);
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

static symbol_t *find_func_symbol(cc_t *cc, const char *name)
{
    for (int i = 0; i < cc->nfuncs; i++) {
        if (strcmp(cc->funcs[i].sym->name, name) == 0)
            return cc->funcs[i].sym;
    }
    return NULL;
}

static symbol_t *find_or_create_func(cc_t *cc, const char *name, int line)
{
    symbol_t *s = find_func_symbol(cc, name);
    if (s != NULL)
        return s;
    return add_global(cc, name, &ty_long_s, true, line);
}

static symbol_t *find_or_create_global(cc_t *cc, const char *name, int line)
{
    symbol_t *g = find_global(cc, name);
    if (g != NULL)
        return g;
    return add_global(cc, name, &ty_long_s, false, line);
}

static void apply_symbol_attrs(cc_t *cc, symbol_t *sym, attr_info_t *a)
{
    (void)cc;
    if (sym == NULL || a == NULL)
        return;
    if (a->weak) sym->is_weak = 1;
    if (a->visibility) sym->visibility = a->visibility;
    if (a->naked) sym->naked = 1;
    if (a->interrupt) sym->interrupt = 1;
    if (a->must_check) sym->must_check = 1;
    if (a->aligned > 0) sym->aligned = a->aligned;
    if (a->section[0] != 0) {
        int i = 0;
        while (a->section[i] != 0 && i < 63) {
            sym->section[i] = a->section[i];
            i++;
        }
        sym->section[i] = 0;
    }
    if (a->is_export) {
        sym->is_export = 1;
        if (a->export_name[0] != 0) {
            int i = 0;
            while (a->export_name[i] != 0 && i < 63) {
                sym->export_name[i] = a->export_name[i];
                i++;
            }
            sym->export_name[i] = 0;
        }
    }
    if (a->is_entry)
        sym->is_entry = 1;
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

static type_t *arith_type(type_t *a, type_t *b)
{
    if ((a && a->is_unsigned) || (b && b->is_unsigned))
        return &ty_ulong_s;
    return &ty_long_s;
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
    bool lcap = type_is_cap(lt);
    bool rcap = type_is_cap(rt);
    if (lcap || rcap) {
        if (kind == ND_EQ || kind == ND_NE) {
            if (lcap != rcap) {
                cc_error(cc, line, "cannot compare capability with integer");
                return NULL;
            }
        } else if (kind == ND_LOGAND || kind == ND_LOGOR) {
            /* capability truthiness is allowed in logical contexts */
        } else {
            cc_error(cc, line, "invalid operation on capability handle");
            return NULL;
        }
    }

    if (kind == ND_ADD) {
        if (lp && is_intish(rt))
            n->ty = decay_type(cc, lt);
        else if (rp && is_intish(lt))
            n->ty = decay_type(cc, rt);
        else if (is_intish(lt) && is_intish(rt))
            n->ty = arith_type(lt, rt);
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
            n->ty = arith_type(lt, rt);
        else {
            cc_error(cc, line, "invalid operands to -");
            return NULL;
        }
    } else if (kind == ND_EQ || kind == ND_NE || kind == ND_LT ||
               kind == ND_LE || kind == ND_GT || kind == ND_GE ||
               kind == ND_LOGAND || kind == ND_LOGOR) {
        n->ty = &ty_int_s;
    } else {
        n->ty = arith_type(lt, rt);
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
    if (n->kind == ND_MEMBER)
        return n->ty != NULL && n->ty->kind != TY_ARRAY;
    return false;
}

static node_t *parse_expr(cc_t *cc);
static node_t *parse_assign(cc_t *cc);
static node_t *parse_unary(cc_t *cc);

static int intrinsic_id(const char *name)
{
    if (strcmp(name, "__builtin_outb") == 0) return INTRIN_OUTB;
    if (strcmp(name, "__builtin_inb") == 0) return INTRIN_INB;
    if (strcmp(name, "__builtin_outw") == 0) return INTRIN_OUTW;
    if (strcmp(name, "__builtin_inw") == 0) return INTRIN_INW;
    if (strcmp(name, "__builtin_outl") == 0) return INTRIN_OUTL;
    if (strcmp(name, "__builtin_inl") == 0) return INTRIN_INL;
    if (strcmp(name, "__builtin_wrmsr") == 0) return INTRIN_WRMSR;
    if (strcmp(name, "__builtin_rdmsr") == 0) return INTRIN_RDMSR;
    if (strcmp(name, "__builtin_halt") == 0) return INTRIN_HALT;
    if (strcmp(name, "__builtin_cli") == 0) return INTRIN_CLI;
    if (strcmp(name, "__builtin_sti") == 0) return INTRIN_STI;
    if (strcmp(name, "__builtin_pause") == 0) return INTRIN_PAUSE;
    if (strcmp(name, "__builtin_popcnt64") == 0) return INTRIN_POPCNT64;
    if (strcmp(name, "__builtin_popcnt32") == 0) return INTRIN_POPCNT32;
    if (strcmp(name, "__sync_lock_test_and_set") == 0) return INTRIN_SYNC_LOCK_TEST_AND_SET;
    if (strcmp(name, "__sync_lock_release") == 0) return INTRIN_SYNC_LOCK_RELEASE;
    if (strcmp(name, "__sync_synchronize") == 0) return INTRIN_SYNC_SYNCHRONIZE;
    if (strcmp(name, "__sync_bool_compare_and_swap") == 0) return INTRIN_SYNC_BOOL_CAS;
    if (strcmp(name, "__sync_val_compare_and_swap") == 0) return INTRIN_SYNC_VAL_CAS;
    if (strcmp(name, "__atomic_load_n") == 0) return INTRIN_ATOMIC_LOAD_N;
    if (strcmp(name, "__atomic_store_n") == 0) return INTRIN_ATOMIC_STORE_N;
    if (strcmp(name, "__atomic_exchange_n") == 0) return INTRIN_ATOMIC_EXCHANGE_N;
    if (strcmp(name, "__atomic_fetch_add") == 0) return INTRIN_ATOMIC_FETCH_ADD;
    if (strcmp(name, "__atomic_fetch_sub") == 0) return INTRIN_ATOMIC_FETCH_SUB;
    if (strcmp(name, "__atomic_fetch_and") == 0) return INTRIN_ATOMIC_FETCH_AND;
    if (strcmp(name, "__atomic_fetch_or") == 0) return INTRIN_ATOMIC_FETCH_OR;
    if (strcmp(name, "__atomic_fetch_xor") == 0) return INTRIN_ATOMIC_FETCH_XOR;
    if (strcmp(name, "__atomic_add_fetch") == 0) return INTRIN_ATOMIC_ADD_FETCH;
    if (strcmp(name, "__atomic_sub_fetch") == 0) return INTRIN_ATOMIC_SUB_FETCH;
    if (strcmp(name, "__atomic_compare_exchange_n") == 0) return INTRIN_ATOMIC_CMPXCHG_N;
    if (strcmp(name, "__atomic_thread_fence") == 0) return INTRIN_ATOMIC_THREAD_FENCE;
    if (strcmp(name, "__atomic_signal_fence") == 0) return INTRIN_ATOMIC_SIGNAL_FENCE;
    if (strcmp(name, "__barrier") == 0 || strcmp(name, "__builtin_barrier") == 0) return INTRIN_BARRIER;
    if (strcmp(name, "__builtin_mmio_read8") == 0) return INTRIN_MMIO_READ8;
    if (strcmp(name, "__builtin_mmio_read16") == 0) return INTRIN_MMIO_READ16;
    if (strcmp(name, "__builtin_mmio_read32") == 0) return INTRIN_MMIO_READ32;
    if (strcmp(name, "__builtin_mmio_read64") == 0) return INTRIN_MMIO_READ64;
    if (strcmp(name, "__builtin_mmio_write8") == 0) return INTRIN_MMIO_WRITE8;
    if (strcmp(name, "__builtin_mmio_write16") == 0) return INTRIN_MMIO_WRITE16;
    if (strcmp(name, "__builtin_mmio_write32") == 0) return INTRIN_MMIO_WRITE32;
    if (strcmp(name, "__builtin_mmio_write64") == 0) return INTRIN_MMIO_WRITE64;
    if (strcmp(name, "__builtin_addrspace_raw") == 0) return INTRIN_ADDRSPACE_RAW;
    return -1;
}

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
            if (ty->kind != TY_VOID) {
                int sas = ptr_base_addr_space(op->ty);
                int tas = ptr_base_addr_space(ty);
                bool sptr = is_ptrish(op->ty);
                if (sas != 0 && sas != tas) {
                    cc_error(cc, line, "invalid cast from address-space pointer");
                    return NULL;
                }
                if (tas != 0 && sptr && sas == 0) {
                    cc_error(cc, line, "invalid cast to address-space pointer");
                    return NULL;
                }
            }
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
        int first = cc->pos - 1;
        advance(cc);
        while (peek(cc)->kind == TK_STR)
            advance(cc);
        int last = cc->pos - 1;
        int total = 0;
        for (int i = first; i <= last; i++)
            total += cc->toks[i].str_len;
        char *buf = (char *)arena_alloc(cc, (size_t)total + 1);
        if (buf == NULL) return NULL;
        int off = 0;
        for (int i = first; i <= last; i++) {
            token_t *st = &cc->toks[i];
            for (int j = 0; j < st->str_len; j++)
                buf[off++] = st->str[j];
        }
        buf[off] = 0;
        int id = add_string(cc, buf, off);
        if (cc->err) return NULL;
        node_t *n = new_node(cc, ND_STR, line);
        if (n == NULL) return NULL;
        n->str_id = id;
        n->ty = ptr_to(cc, &ty_char_s);
        return n;
    }

    if (is_kw(cc, "_Generic") && peek_n(cc, 1)->kind == TK_PUNCT &&
        tok_text_is(peek_n(cc, 1), "(")) {
        advance(cc); // _Generic
        advance(cc); // (
        node_t *ctrl = parse_assign(cc);
        if (ctrl == NULL) return NULL;
        if (!expect_punct(cc, ",")) return NULL;
        type_t *ct = decay_type(cc, ctrl->ty);
        node_t *chosen = NULL;
        node_t *def = NULL;
        for (;;) {
            type_t *aty = NULL;
            int is_default = 0;
            if (consume_kw(cc, "default")) {
                is_default = 1;
            } else {
                aty = parse_type(cc);
                if (aty == NULL) return NULL;
            }
            if (!expect_punct(cc, ":")) return NULL;
            node_t *val = parse_assign(cc);
            if (val == NULL) return NULL;
            if (is_default) {
                def = val;
            } else if (chosen == NULL && types_compatible(ct, aty)) {
                chosen = val;
            }
            if (consume_punct(cc, ","))
                continue;
            break;
        }
        if (!expect_punct(cc, ")")) return NULL;
        if (chosen != NULL) return chosen;
        if (def != NULL) return def;
        cc_error(cc, line, "no matching _Generic association");
        return NULL;
    }

    if (is_kw(cc, "_Alignof") || is_kw(cc, "alignof")) {
        advance(cc);
        if (!expect_punct(cc, "(")) return NULL;
        type_t *ty = parse_type(cc);
        if (ty == NULL) return NULL;
        if (!expect_punct(cc, ")")) return NULL;
        return new_num(cc, (int64_t)(ty->align ? ty->align : 1), line);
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
            if (e->kind == ND_STR)
                return new_num(cc, (int64_t)cc->strings[e->str_id].len + 1, line);
            return new_num(cc, (int64_t)(e->ty ? e->ty->size : 0), line);
        }
        node_t *e = parse_unary(cc);
        if (e == NULL) return NULL;
        if (e->kind == ND_STR)
            return new_num(cc, (int64_t)cc->strings[e->str_id].len + 1, line);
        return new_num(cc, (int64_t)(e->ty ? e->ty->size : 0), line);
    }

    if (t->kind == TK_IDENT) {
        char name[128];
        int nlen = t->len < 127 ? t->len : 127;
        for (int i = 0; i < nlen; i++)
            name[i] = t->start[i];
        name[nlen] = 0;
        advance(cc);

        int iid = intrinsic_id(name);
        if (iid >= 0 && consume_punct(cc, "(")) {
            node_t *n = new_node(cc, ND_INTRIN, line);
            if (n == NULL) return NULL;
            n->op = iid;
            node_t *args[6];
            int nargs = 0;
            if (!consume_punct(cc, ")")) {
                for (;;) {
                    node_t *a = parse_assign(cc);
                    if (a == NULL) return NULL;
                    if (nargs >= 6) {
                        cc_error(cc, line, "too many intrinsic arguments");
                        return NULL;
                    }
                    args[nargs++] = a;
                    if (consume_punct(cc, ")"))
                        break;
                    if (!expect_punct(cc, ","))
                        return NULL;
                }
            }
            int minargs = -1, maxargs = 6;
            switch (iid) {
            case INTRIN_HALT: case INTRIN_PAUSE: case INTRIN_BARRIER:
            case INTRIN_SYNC_SYNCHRONIZE: case INTRIN_CLI:
                minargs = 0; maxargs = 0; break;
            case INTRIN_STI: case INTRIN_INB: case INTRIN_INW: case INTRIN_INL:
            case INTRIN_RDMSR: case INTRIN_POPCNT64: case INTRIN_POPCNT32:
            case INTRIN_SYNC_LOCK_RELEASE: case INTRIN_ATOMIC_THREAD_FENCE:
            case INTRIN_ATOMIC_SIGNAL_FENCE:
            case INTRIN_MMIO_READ8: case INTRIN_MMIO_READ16:
            case INTRIN_MMIO_READ32: case INTRIN_MMIO_READ64:
            case INTRIN_ADDRSPACE_RAW:
                minargs = 1; maxargs = 1; break;
            case INTRIN_OUTB: case INTRIN_OUTW: case INTRIN_OUTL:
            case INTRIN_WRMSR: case INTRIN_SYNC_LOCK_TEST_AND_SET:
            case INTRIN_MMIO_WRITE8: case INTRIN_MMIO_WRITE16:
            case INTRIN_MMIO_WRITE32: case INTRIN_MMIO_WRITE64:
                minargs = 2; maxargs = 2; break;
            case INTRIN_ATOMIC_LOAD_N:
                minargs = 2; maxargs = 2; break;
            case INTRIN_ATOMIC_STORE_N: case INTRIN_ATOMIC_EXCHANGE_N:
            case INTRIN_ATOMIC_FETCH_ADD: case INTRIN_ATOMIC_FETCH_SUB:
            case INTRIN_ATOMIC_FETCH_AND: case INTRIN_ATOMIC_FETCH_OR:
            case INTRIN_ATOMIC_FETCH_XOR: case INTRIN_ATOMIC_ADD_FETCH:
            case INTRIN_ATOMIC_SUB_FETCH: case INTRIN_SYNC_BOOL_CAS:
            case INTRIN_SYNC_VAL_CAS:
                minargs = 3; maxargs = 3; break;
            case INTRIN_ATOMIC_CMPXCHG_N:
                minargs = 6; maxargs = 6; break;
            default: break;
            }
            if (minargs >= 0 && (nargs < minargs || nargs > maxargs)) {
                cc_error(cc, line, "wrong number of intrinsic arguments");
                return NULL;
            }
            bool mem_intrin =
                iid == INTRIN_SYNC_LOCK_TEST_AND_SET ||
                iid == INTRIN_SYNC_LOCK_RELEASE ||
                iid == INTRIN_SYNC_BOOL_CAS || iid == INTRIN_SYNC_VAL_CAS ||
                (iid >= INTRIN_ATOMIC_LOAD_N && iid <= INTRIN_ATOMIC_CMPXCHG_N) ||
                (iid >= INTRIN_MMIO_READ8 && iid <= INTRIN_MMIO_WRITE64);
            if (mem_intrin && nargs > 0 && args[0]->ty != NULL) {
                type_t *at = args[0]->ty;
                if (!is_ptrish(at)) {
                    cc_error(cc, line, "memory intrinsic requires a pointer");
                    return NULL;
                }
                if (type_is_user_pointer(at)) {
                    cc_error(cc, line, "cannot dereference __user pointer directly");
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
            type_t *argbase = &ty_long_s;
            if (nargs > 0 && args[0]->ty != NULL) {
                type_t *at = args[0]->ty;
                if ((at->kind == TY_PTR || at->kind == TY_ARRAY) && at->base != NULL)
                    argbase = at->base;
            }
            if (iid == INTRIN_OUTB || iid == INTRIN_OUTW || iid == INTRIN_OUTL ||
                iid == INTRIN_WRMSR || iid == INTRIN_HALT || iid == INTRIN_STI ||
                iid == INTRIN_PAUSE || iid == INTRIN_SYNC_LOCK_RELEASE ||
                iid == INTRIN_SYNC_SYNCHRONIZE || iid == INTRIN_ATOMIC_STORE_N ||
                iid == INTRIN_ATOMIC_THREAD_FENCE || iid == INTRIN_ATOMIC_SIGNAL_FENCE ||
                iid == INTRIN_BARRIER ||
                iid == INTRIN_MMIO_WRITE8 || iid == INTRIN_MMIO_WRITE16 ||
                iid == INTRIN_MMIO_WRITE32 || iid == INTRIN_MMIO_WRITE64)
                n->ty = &ty_void_s;
            else if (iid == INTRIN_RDMSR || iid == INTRIN_POPCNT64 ||
                     iid == INTRIN_MMIO_READ64 || iid == INTRIN_ADDRSPACE_RAW)
                n->ty = &ty_long_s;
            else if (iid == INTRIN_POPCNT32 || iid == INTRIN_MMIO_READ8 ||
                     iid == INTRIN_MMIO_READ16 || iid == INTRIN_MMIO_READ32)
                n->ty = &ty_uint_s;
            else if (iid == INTRIN_ATOMIC_LOAD_N || iid == INTRIN_ATOMIC_EXCHANGE_N ||
                     iid == INTRIN_ATOMIC_FETCH_ADD || iid == INTRIN_ATOMIC_FETCH_SUB ||
                     iid == INTRIN_ATOMIC_FETCH_AND || iid == INTRIN_ATOMIC_FETCH_OR ||
                     iid == INTRIN_ATOMIC_FETCH_XOR || iid == INTRIN_ATOMIC_ADD_FETCH ||
                     iid == INTRIN_ATOMIC_SUB_FETCH || iid == INTRIN_SYNC_VAL_CAS)
                n->ty = argbase;
            else
                n->ty = &ty_int_s;
            return n;
        }

        if (strcmp(name, "__builtin_offsetof") == 0 && consume_punct(cc, "(")) {
            type_t *ty = parse_type(cc);
            if (ty == NULL || ty->kind != TY_STRUCT) {
                cc_error(cc, line, "__builtin_offsetof needs a struct/union type");
                return NULL;
            }
            if (!expect_punct(cc, ",")) return NULL;
            token_t *mt = peek(cc);
            if (mt->kind != TK_IDENT) {
                cc_error(cc, line, "expected member name");
                return NULL;
            }
            char mname[128];
            int mn = mt->len < 127 ? mt->len : 127;
            for (int k = 0; k < mn; k++) mname[k] = mt->start[k];
            mname[mn] = 0;
            advance(cc);
            member_t *m = find_member(ty, mname);
            if (m == NULL) {
                cc_error(cc, line, "unknown member in __builtin_offsetof");
                return NULL;
            }
            if (!expect_punct(cc, ")")) return NULL;
            return new_num(cc, m->offset, line);
        }
        if ((strcmp(name, "__builtin_expect") == 0 || strcmp(name, "__builtin_expect_with_probability") == 0) &&
            consume_punct(cc, "(")) {
            node_t *e = parse_assign(cc);
            if (e == NULL) return NULL;
            if (!expect_punct(cc, ",")) return NULL;
            node_t *ignored = parse_assign(cc);
            (void)ignored;
            if (strcmp(name, "__builtin_expect_with_probability") == 0) {
                if (!expect_punct(cc, ",")) return NULL;
                node_t *ignored2 = parse_assign(cc);
                (void)ignored2;
            }
            if (!expect_punct(cc, ")")) return NULL;
            return e;
        }
        if (strcmp(name, "__builtin_unreachable") == 0 && consume_punct(cc, "(")) {
            if (!expect_punct(cc, ")")) return NULL;
            return new_num(cc, 0, line);
        }
        if (strcmp(name, "__syscall") == 0 && consume_punct(cc, "(")) {
            node_t *n = new_node(cc, ND_SYSCALL, line);
            if (n == NULL) return NULL;
            node_t *args[6];
            int nargs = 0;
            if (!consume_punct(cc, ")")) {
                for (;;) {
                    node_t *a = parse_assign(cc);
                    if (a == NULL) return NULL;
                    if (nargs >= 6) {
                        cc_error(cc, line, "too many __syscall arguments (max 6)");
                        return NULL;
                    }
                    args[nargs++] = a;
                    if (consume_punct(cc, ")"))
                        break;
                    if (!expect_punct(cc, ","))
                        return NULL;
                }
            }
            if (nargs == 0) {
                cc_error(cc, line, "__syscall needs a syscall number");
                return NULL;
            }
            n->args = (node_t **)arena_alloc(cc, (size_t)nargs * sizeof(node_t *));
            if (n->args == NULL) return NULL;
            for (int i = 0; i < nargs; i++)
                n->args[i] = args[i];
            n->nargs = nargs;
            n->ty = &ty_long_s;
            return n;
        }

        symbol_t *sym = find_local(cc, name);
        if (sym == NULL) {
            for (enum_entry_t *e = cc->enums; e != NULL; e = e->next) {
                if (strcmp(e->name, name) == 0)
                    return new_num(cc, e->val, line);
            }
            sym = find_global(cc, name);
            if (sym == NULL) {
                sym = find_func_symbol(cc, name);
                if (sym == NULL) {
                    if (is_punct(cc, "("))
                        sym = find_or_create_func(cc, name, line);
                    else
                        sym = find_or_create_global(cc, name, line);
                }
            }
        }
        if (sym == NULL) return NULL;
        node_t *n = new_node(cc, ND_VAR, line);
        if (n == NULL) return NULL;
        n->sym = sym;
        if (sym->is_func) {
            type_t *ft = new_type(cc, TY_FUNC, 1, 1, sym->ty ? sym->ty : &ty_long_s, 0);
            if (ft == NULL) return NULL;
            n->ty = ptr_to(cc, ft);
        } else {
            n->ty = sym->ty;
        }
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
        if (is_punct(cc, "(")) {
            int line = peek(cc)->line;
            advance(cc);
            node_t *n;
            if (e->kind == ND_VAR && e->sym != NULL && e->sym->is_func) {
                n = new_node(cc, ND_CALL, line);
                if (n == NULL) return NULL;
                n->sym = e->sym;
                n->ty = e->sym->ty ? e->sym->ty : &ty_long_s;
            } else {
                type_t *ct = e->ty;
                if (ct == NULL || ct->kind != TY_PTR || ct->base == NULL ||
                    ct->base->kind != TY_FUNC) {
                    cc_error(cc, line, "called object is not a function");
                    return NULL;
                }
                n = new_node(cc, ND_ICALL, line);
                if (n == NULL) return NULL;
                n->lhs = e;
                n->ty = ct->base->base ? ct->base->base : &ty_long_s;
            }
            node_t *args[16];
            int nargs = 0;
            if (!consume_punct(cc, ")")) {
                for (;;) {
                    node_t *a = parse_assign(cc);
                    if (a == NULL) return NULL;
                    if (nargs >= 16) {
                        cc_error(cc, line, "too many arguments (max 16)");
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
            if (n->kind == ND_CALL && n->sym != NULL && n->sym->fid >= 0 &&
                n->sym->fid < cc->nfuncs) {
                func_t *callee = &cc->funcs[n->sym->fid];
                for (int i = 0; i < nargs && i < callee->nparams; i++) {
                    if (callee->params[i] == NULL)
                        continue;
                    check_cap_conv(cc, callee->params[i]->ty, args[i]->ty, line,
                                   "argument passes capability to non-capability or vice versa");
                    if (cc->err) return NULL;
                }
            }
            e = n;
        } else if (is_punct(cc, "[")) {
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
            check_deref_allowed(cc, add->ty, line);
            if (cc->err) return NULL;
            type_t *base = decay_type(cc, add->ty)->base;
            node_t *d = new_node(cc, ND_DEREF, line);
            if (d == NULL) return NULL;
            d->lhs = add;
            d->ty = base;
            e = d;
        } else if (is_punct(cc, ".") || is_punct(cc, "->")) {
            bool arrow = is_punct(cc, "->");
            int line = peek(cc)->line;
            advance(cc);
            token_t *mt = peek(cc);
            if (mt->kind != TK_IDENT) {
                cc_error(cc, line, "expected member name");
                return NULL;
            }
            char mname[128];
            int mn = mt->len < 127 ? mt->len : 127;
            for (int i = 0; i < mn; i++) mname[i] = mt->start[i];
            mname[mn] = 0;
            advance(cc);
            node_t *base = e;
            if (arrow) {
                if (!is_ptrish(base->ty)) {
                    cc_error(cc, line, "-> requires a pointer to struct");
                    return NULL;
                }
                check_deref_allowed(cc, base->ty, line);
                if (cc->err) return NULL;
                type_t *bt = decay_type(cc, base->ty)->base;
                node_t *d = new_node(cc, ND_DEREF, line);
                if (d == NULL) return NULL;
                d->lhs = base;
                d->ty = bt;
                base = d;
            }
            if (base->ty == NULL || base->ty->kind != TY_STRUCT) {
                cc_error(cc, line, "member access on non-struct");
                return NULL;
            }
            member_t *m = find_member(base->ty, mname);
            if (m == NULL) {
                cc_error(cc, line, "unknown struct member");
                return NULL;
            }
            node_t *mem = new_node(cc, ND_MEMBER, line);
            if (mem == NULL) return NULL;
            mem->lhs = base;
            type_t *mty = m->ty;
            if (base->ty != NULL && base->ty->addr_space != 0 &&
                mty != NULL && mty->addr_space == 0) {
                type_qual_t mq;
                memset(&mq, 0, sizeof(mq));
                mq.addr_space = base->ty->addr_space;
                mty = apply_type_qual(cc, mty, &mq);
            }
            mem->ty = mty;
            mem->ival = m->offset;
            mem->bit_width = m->bit_width;
            mem->bit_offset = m->bit_offset;
            e = mem;
        } else if (is_punct(cc, "++") || is_punct(cc, "--")) {
            bool inc = is_punct(cc, "++");
            int line = peek(cc)->line;
            advance(cc);
            if (!is_lvalue(e) || (e->ty && e->ty->kind == TY_STRUCT)) {
                cc_error(cc, line, "operand of ++/-- is not an lvalue");
                return NULL;
            }
            if (type_is_cap(e->ty)) {
                cc_error(cc, line, "invalid ++/-- on capability handle");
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
        if (type_is_cap(op->ty)) {
            cc_error(cc, line, "invalid unary - on capability handle");
            return NULL;
        }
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
        if (type_is_cap(op->ty)) {
            cc_error(cc, line, "invalid unary ~ on capability handle");
            return NULL;
        }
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
        check_deref_allowed(cc, op->ty, line);
        if (cc->err) return NULL;
        node_t *n = new_node(cc, ND_DEREF, line);
        n->lhs = op;
        n->ty = decay_type(cc, op->ty)->base;
        return n;
    }
    if (consume_punct(cc, "&")) {
        node_t *op = parse_unary(cc);
        if (op == NULL) return NULL;
        if ((!is_lvalue(op) && !(op->kind == ND_VAR && op->ty && op->ty->kind == TY_ARRAY)) ||
            (op->kind == ND_MEMBER && op->bit_width > 0)) {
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
        if (!is_lvalue(op) || (op->ty && op->ty->kind == TY_STRUCT)) {
            cc_error(cc, line, "operand of ++/-- is not an lvalue");
            return NULL;
        }
        if (type_is_cap(op->ty)) {
            cc_error(cc, line, "invalid ++/-- on capability handle");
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
        if (type_is_cap(t->ty) || type_is_cap(e->ty)) {
            if (!(type_is_cap(t->ty) && type_is_cap(e->ty))) {
                cc_error(cc, line, "conditional mixes capability and non-capability");
                return NULL;
            }
            n->ty = t->ty;
        } else {
            bool tp = is_ptrish(t->ty), ep = is_ptrish(e->ty);
            bool tnull = (t->kind == ND_NUM && t->ival == 0);
            bool enull = (e->kind == ND_NUM && e->ival == 0);
            if (tp && ep) {
                if (cap_type_mismatch(t->ty, e->ty)) {
                    cc_error(cc, line, "conditional mixes capability and non-capability");
                    return NULL;
                }
                if (addr_space_mismatch(t->ty, e->ty)) {
                    cc_error(cc, line, "conditional mixes address spaces");
                    return NULL;
                }
                n->ty = t->ty;
            } else if (tp && enull) {
                n->ty = t->ty;
            } else if (ep && tnull) {
                n->ty = e->ty;
            } else if (ptr_base_addr_space(t->ty) || ptr_base_addr_space(e->ty)) {
                cc_error(cc, line, "conditional mixes address spaces");
                return NULL;
            } else {
                n->ty = &ty_long_s;
            }
        }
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
    if (l->ty && l->ty->kind == TY_STRUCT) {
        if (op != OP_NONE || r->ty == NULL || r->ty->kind != TY_STRUCT || !is_lvalue(r)) {
            cc_error(cc, line, "invalid struct assignment");
            return NULL;
        }
    }
    if (op != OP_NONE && (type_is_cap(l->ty) || type_is_cap(r->ty))) {
        cc_error(cc, line, "invalid compound assignment on capability handle");
        return NULL;
    }
    check_cap_conv(cc, l->ty, r->ty, line, "implicit conversion between capability and non-capability");
    if (cc->err) return NULL;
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
    type_qual_t q;
    memset(&q, 0, sizeof(q));
    parse_type_qualifiers(cc, &q);
    if (q.is_atomic && is_punct(cc, "(")) {
        advance(cc);
        type_t *inner = parse_type(cc);
        if (inner == NULL)
            return NULL;
        if (!expect_punct(cc, ")"))
            return NULL;
        return apply_type_qual(cc, inner, &q);
    }
    type_t *t = NULL;
    if (consume_kw(cc, "struct")) t = parse_record_type(cc, false);
    else if (consume_kw(cc, "union")) t = parse_record_type(cc, true);
    else if (consume_kw(cc, "enum")) t = parse_enum_type(cc);
    else {
        bool is_unsigned = false, is_signed = false, is_short = false;
        for (;;) {
            if (consume_kw(cc, "unsigned")) { is_unsigned = true; continue; }
            if (consume_kw(cc, "signed")) { is_signed = true; continue; }
            if (consume_kw(cc, "short")) { is_short = true; continue; }
            break;
        }
        (void)is_signed;
        if (consume_kw(cc, "int")) {
            t = is_short ? (is_unsigned ? &ty_ushort_s : &ty_short_s)
                         : (is_unsigned ? &ty_uint_s : &ty_int_s);
        } else if (consume_kw(cc, "long")) {
            (void)consume_kw(cc, "long");
            (void)consume_kw(cc, "int");
            t = is_unsigned ? &ty_ulong_s : &ty_long_s;
        } else if (consume_kw(cc, "char")) {
            t = is_unsigned ? &ty_uchar_s : &ty_char_s;
        } else if (consume_kw(cc, "_Bool")) {
            t = &ty_bool_s;
        } else if (consume_kw(cc, "void")) {
            t = &ty_void_s;
        } else if (is_short) {
            t = is_unsigned ? &ty_ushort_s : &ty_short_s;
        } else if (is_unsigned || is_signed) {
            t = is_unsigned ? &ty_uint_s : &ty_int_s;
        } else if (is_kw(cc, "typeof") || is_kw(cc, "__typeof__") || is_kw(cc, "__typeof")) {
            advance(cc);
            if (!expect_punct(cc, "("))
                return NULL;
            type_t *ty = NULL;
            if (is_type_start(cc))
                ty = parse_type(cc);
            else {
                node_t *e = parse_expr(cc);
                if (e == NULL) return NULL;
                ty = e->ty;
            }
            if (ty == NULL || !expect_punct(cc, ")"))
                return NULL;
            t = ty;
        } else {
            token_t *tok = peek(cc);
            if (tok->kind == TK_IDENT) {
                char name[128];
                int n = tok->len < 127 ? tok->len : 127;
                for (int i = 0; i < n; i++) name[i] = tok->start[i];
                name[n] = 0;
                type_t *td = find_typedef(cc, name);
                if (td != NULL) {
                    advance(cc);
                    t = td;
                }
            }
        }
    }
    if (t == NULL) {
        if (!cc->err)
            cc_error(cc, peek(cc)->line, "expected type");
        return NULL;
    }
    return apply_type_qual(cc, t, &q);
}

// Parse: IDENT ( '[' [NUM] ']' )?
static bool eval_const(node_t *n, int64_t *out);

static type_t *parse_declarator(cc_t *cc, type_t *base, char *name_out, int name_cap, int line)
{
    if (is_punct(cc, "(")) {
        advance(cc);
        int stars = 0;
        while (consume_punct(cc, "*"))
            stars++;
        if (stars == 0) {
            cc_error(cc, line, "unsupported parenthesized declarator");
            return NULL;
        }
        token_t *nt = peek(cc);
        if (nt->kind != TK_IDENT) {
            cc_error(cc, line, "expected function pointer name");
            return NULL;
        }
        int nlen = nt->len < (name_cap - 1) ? nt->len : (name_cap - 1);
        for (int i = 0; i < nlen; i++)
            name_out[i] = nt->start[i];
        name_out[nlen] = 0;
        advance(cc);
        if (!expect_punct(cc, ")"))
            return NULL;
        if (!expect_punct(cc, "("))
            return NULL;
        int depth = 1;
        while (depth > 0 && peek(cc)->kind != TK_EOF) {
            if (is_punct(cc, "(")) { depth++; advance(cc); }
            else if (is_punct(cc, ")")) { depth--; advance(cc); }
            else advance(cc);
        }
        if (depth != 0) {
            cc_error(cc, line, "unterminated function pointer params");
            return NULL;
        }
        type_t *ft = new_type(cc, TY_FUNC, 1, 1, base, 0);
        if (ft == NULL) return NULL;
        type_t *ty = ptr_to(cc, ft);
        for (int i = 1; i < stars; i++)
            ty = ptr_to(cc, ty);
        return ty;
    }

    parse_attributes(cc, &cc->pending_attr);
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
    parse_attributes(cc, &cc->pending_attr);

    type_t *ty = base;
    int dims[4];
    int ndims = 0;
    while (consume_punct(cc, "[")) {
        int len = -1;
        if (!consume_punct(cc, "]")) {
            node_t *szexpr = parse_cond(cc);
            int64_t szval = 0;
            if (szexpr == NULL || !eval_const(szexpr, &szval)) {
                cc_error(cc, line, "array size must be a constant expression");
                return NULL;
            }
            if (szval < 0 || szval > (1024 * 1024 * 1024)) {
                cc_error(cc, line, "array size out of range");
                return NULL;
            }
            len = (int)szval;
            if (!expect_punct(cc, "]"))
                return NULL;
        }
        parse_attributes(cc, &cc->pending_attr);
        if (ndims >= 4) {
            cc_error(cc, line, "too many array dimensions");
            return NULL;
        }
        dims[ndims++] = len;
    }
    parse_attributes(cc, &cc->pending_attr);
    for (int i = ndims - 1; i >= 0; i--)
        ty = array_of(cc, ty, dims[i]);
    return ty;
}

static bool eval_const(node_t *n, int64_t *out);

static member_t *find_member(type_t *ty, const char *name)
{
    if (ty == NULL || ty->kind != TY_STRUCT)
        return NULL;
    for (member_t *m = ty->members; m != NULL; m = m->next)
        if (strcmp(m->name, name) == 0)
            return m;
    return NULL;
}

static type_t *find_struct_tag(cc_t *cc, const char *name)
{
    for (struct_tag_t *t = cc->struct_tags; t != NULL; t = t->next)
        if (strcmp(t->name, name) == 0)
            return t->ty;
    return NULL;
}

static int parse_record_attributes(cc_t *cc, attr_info_t *out)
{
    parse_attributes(cc, out);
    return out->packed;
}

static type_t *parse_record_type(cc_t *cc, bool is_union)
{
    int line = peek(cc)->line;
    attr_info_t saved_pending;
    saved_pending = cc->pending_attr;
    attr_info_t attrs;
    memset(&attrs, 0, sizeof(attrs));
    // Attributes placed before `struct`/`union` (e.g. typedef
    // __attribute__((packed)) struct { ... } T) belong to the record type.
    attrs.packed = saved_pending.packed;
    attrs.aligned = saved_pending.aligned;
    attrs.addr_space = saved_pending.addr_space;
    int packed = parse_record_attributes(cc, &attrs);
    char tag[128];
    tag[0] = 0;
    if (peek(cc)->kind == TK_IDENT) {
        token_t *t = peek(cc);
        int n = t->len < 127 ? t->len : 127;
        for (int i = 0; i < n; i++) tag[i] = t->start[i];
        tag[n] = 0;
        advance(cc);
    }
    packed |= parse_record_attributes(cc, &attrs);
    if (!is_punct(cc, "{")) {
        if (tag[0] == 0) {
            cc_error(cc, line, "expected struct tag or body");
            return NULL;
        }
        type_t *ty = find_struct_tag(cc, tag);
        if (ty == NULL) {
            // Forward declaration: register an incomplete tag; a later definition
            // completes it in place. Pointers to it are valid immediately.
            ty = new_type(cc, TY_STRUCT, 0, 1, NULL, 0);
            if (ty == NULL) return NULL;
            ty->is_union = is_union ? 1 : 0;
            struct_tag_t *st = (struct_tag_t *)arena_alloc(cc, sizeof(struct_tag_t));
            if (st == NULL) return NULL;
            st->name = arena_strndup(cc, tag, (int)strlen(tag));
            st->ty = ty;
            st->next = cc->struct_tags;
            cc->struct_tags = st;
        }
        return ty;
    }
    advance(cc); // {

    type_t *ty = NULL;
    if (tag[0] != 0) {
        type_t *existing = find_struct_tag(cc, tag);
        if (existing != NULL) {
            ty = existing;
        } else {
            ty = new_type(cc, TY_STRUCT, 0, 1, NULL, 0);
            if (ty == NULL) return NULL;
            struct_tag_t *st = (struct_tag_t *)arena_alloc(cc, sizeof(struct_tag_t));
            if (st == NULL) return NULL;
            st->name = arena_strndup(cc, tag, (int)strlen(tag));
            st->ty = ty;
            st->next = cc->struct_tags;
            cc->struct_tags = st;
        }
    } else {
        ty = new_type(cc, TY_STRUCT, 0, 1, NULL, 0);
        if (ty == NULL) return NULL;
    }
    ty->is_union = is_union ? 1 : 0;
    member_t *head = NULL, *tail = NULL;
    size_t cur_off = 0, max_align = 1, max_size = 0;
    int bit_active = 0;
    int seen_flex = 0;
    size_t bit_unit_off = 0, bit_unit_size = 0, bit_pos = 0;

    while (!is_punct(cc, "}") && peek(cc)->kind != TK_EOF) {
        memset(&cc->pending_attr, 0, sizeof(cc->pending_attr));
        type_t *base0 = parse_base_type(cc);
        if (cc->err) return NULL;
        for (;;) {
            type_t *mt = parse_stars(cc, base0);
            char mname[128];
            if (is_punct(cc, ":")) {
                // Unnamed bitfield: `unsigned : 3;` or zero-width `int : 0;`.
                mname[0] = '_'; mname[1] = 'a'; mname[2] = 'n'; mname[3] = 'o'; mname[4] = 'n'; mname[5] = 0;
            } else {
                mt = parse_declarator(cc, mt, mname, sizeof(mname), peek(cc)->line);
                if (mt == NULL) return NULL;
            }
            size_t malign = mt->align;
            if (cc->pending_attr.aligned > 0 &&
                (size_t)cc->pending_attr.aligned > malign)
                malign = (size_t)cc->pending_attr.aligned;
            if (seen_flex) {
                cc_error(cc, line, "flexible array member must be last");
                return NULL;
            }
            if (mt->kind == TY_VOID ||
                (mt->kind == TY_STRUCT && mt->size == 0 && mt->members == NULL)) {
                cc_error(cc, line, "invalid struct member type");
                return NULL;
            }
            if (mt->kind == TY_ARRAY && mt->array_len < 0) {
                if (is_union) {
                    cc_error(cc, line, "flexible array member in union");
                    return NULL;
                }
                seen_flex = 1;
            }
            int bit_width = 0;
            if (consume_punct(cc, ":")) {
                token_t *wt = peek(cc);
                if (wt->kind != TK_NUM || wt->val < 0 || wt->val > 64) {
                    cc_error(cc, line, "bad bitfield width");
                    return NULL;
                }
                bit_width = (int)wt->val;
                advance(cc);
                if (mt->kind != TY_CHAR && mt->kind != TY_INT && mt->kind != TY_LONG) {
                    cc_error(cc, line, "bitfield requires integer type");
                    return NULL;
                }
                if (bit_width > (int)(mt->size * 8)) {
                    cc_error(cc, line, "bitfield wider than storage unit");
                    return NULL;
                }
                if (bit_width == 0) {
                    if (!is_union) {
                        cur_off = align_up(cur_off, malign);
                        bit_active = 0;
                    }
                    if (malign > max_align)
                        max_align = malign;
                    if (consume_punct(cc, ","))
                        continue;
                    if (!expect_punct(cc, ";"))
                        return NULL;
                    break;
                }
            }
            member_t *m = (member_t *)arena_alloc(cc, sizeof(member_t));
            if (m == NULL) return NULL;
            m->name = arena_strndup(cc, mname, (int)strlen(mname));
            m->ty = mt;
            m->bit_width = bit_width;
            if (bit_width > 0 && packed) {
                cc_error(cc, line, "packed bitfields unsupported");
                return NULL;
            }
            if (bit_width > 0) {
                if (is_union) {
                    m->offset = 0;
                    m->bit_offset = 0;
                    if (mt->size > max_size) max_size = mt->size;
                } else {
                    if (bit_active && bit_unit_size == mt->size &&
                        bit_pos + (size_t)bit_width <= mt->size * 8) {
                        m->offset = (int)bit_unit_off;
                        m->bit_offset = (int)bit_pos;
                        bit_pos += (size_t)bit_width;
                    } else {
                        cur_off = align_up(cur_off, malign);
                        bit_unit_off = cur_off;
                        bit_unit_size = mt->size;
                        bit_pos = (size_t)bit_width;
                        bit_active = 1;
                        m->offset = (int)bit_unit_off;
                        m->bit_offset = 0;
                        cur_off += mt->size;
                    }
                }
            } else if (is_union) {
                bit_active = 0;
                m->offset = 0;
                if (mt->size > max_size) max_size = mt->size;
            } else {
                bit_active = 0;
                if (!packed)
                    cur_off = align_up(cur_off, malign);
                m->offset = (int)cur_off;
                cur_off += mt->size;
            }
            if (malign > max_align) max_align = malign;
            if (head == NULL) head = m; else tail->next = m;
            tail = m;
            if (consume_punct(cc, ","))
                continue;
            if (!expect_punct(cc, ";"))
                return NULL;
            break;
        }
        memset(&cc->pending_attr, 0, sizeof(cc->pending_attr));
    }
    if (!expect_punct(cc, "}"))
        return NULL;
    attr_info_t post;
    memset(&post, 0, sizeof(post));
    parse_record_attributes(cc, &post);
    if (post.packed)
        packed = 1;
    size_t req_align = 0;
    if (attrs.aligned > 0 && (size_t)attrs.aligned > req_align)
        req_align = (size_t)attrs.aligned;
    if (post.aligned > 0 && (size_t)post.aligned > req_align)
        req_align = (size_t)post.aligned;
    if (req_align > max_align)
        max_align = req_align;
    if (packed) {
        if (!is_union) {
            size_t off = 0;
            for (member_t *m = head; m != NULL; m = m->next) {
                if (m->bit_width > 0) {
                    cc_error(cc, line, "packed bitfields unsupported");
                    return NULL;
                }
                m->offset = (int)off;
                off += m->ty->size;
            }
            cur_off = off;
        }
    }
    ty->members = head;
    ty->align = packed ? (req_align ? req_align : 1) : max_align;
    if (is_union)
        ty->size = align_up(max_size, ty->align ? ty->align : 1);
    else
        ty->size = packed ? align_up(cur_off, ty->align ? ty->align : 1)
                          : align_up(cur_off, max_align);
    ty->is_packed = packed;
    cc->pending_attr = saved_pending;

    return ty;
}

static type_t *parse_enum_type(cc_t *cc)
{
    int line = peek(cc)->line;
    if (peek(cc)->kind == TK_IDENT)
        advance(cc); // optional tag
    if (!is_punct(cc, "{"))
        return &ty_int_s;
    advance(cc);
    int64_t next_val = 0;
    while (!is_punct(cc, "}") && peek(cc)->kind != TK_EOF) {
        token_t *nt = peek(cc);
        if (nt->kind != TK_IDENT) {
            cc_error(cc, line, "expected enumerator name");
            return NULL;
        }
        char name[128];
        int n = nt->len < 127 ? nt->len : 127;
        for (int i = 0; i < n; i++) name[i] = nt->start[i];
        name[n] = 0;
        advance(cc);
        if (consume_punct(cc, "=")) {
            node_t *e = parse_assign(cc);
            if (e == NULL) return NULL;
            if (!eval_const(e, &next_val)) {
                cc_error(cc, line, "enum value must be constant");
                return NULL;
            }
        }
        enum_entry_t *en = (enum_entry_t *)arena_alloc(cc, sizeof(enum_entry_t));
        if (en == NULL) return NULL;
        en->name = arena_strndup(cc, name, (int)strlen(name));
        en->val = next_val++;
        en->next = cc->enums;
        cc->enums = en;
        if (consume_punct(cc, ","))
            continue;
        break;
    }
    if (!expect_punct(cc, "}"))
        return NULL;
    return &ty_int_s;
}

static node_t *parse_stmt(cc_t *cc);
static node_t *parse_block(cc_t *cc);

static int add_ginit(cc_t *cc, symbol_t *sym, int off, int kind, int size,
                     int64_t val, int str_id)
{
    ginit_t *e = (ginit_t *)arena_alloc(cc, sizeof(ginit_t));
    if (e == NULL)
        return -1;
    e->off = off;
    e->kind = kind;
    e->size = size;
    e->val = val;
    e->str_id = str_id;
    e->next = NULL;
    if (sym->ginit_tail != NULL)
        sym->ginit_tail->next = e;
    else
        sym->ginit = e;
    sym->ginit_tail = e;
    return 0;
}

static void append_stmt(node_t **head, node_t **tail, node_t *st)
{
    if (*head == NULL) *head = st; else (*tail)->next = st;
    *tail = st;
}

static int count_init_items(cc_t *cc)
{
    int pos = cc->pos;
    if (pos >= cc->ntoks)
        return -1;
    token_t *t0 = &cc->toks[pos];
    if (t0->kind != TK_PUNCT || !tok_text_is(t0, "{"))
        return -1;
    pos++;
    int depth = 0;
    int count = 0;
    int any = 0;
    while (pos < cc->ntoks) {
        token_t *t = &cc->toks[pos];
        if (t->kind == TK_EOF)
            return -1;
        if (t->kind == TK_PUNCT) {
            if (tok_text_is(t, "{") || tok_text_is(t, "(") || tok_text_is(t, "[")) {
                depth++;
                any = 1;
            } else if (tok_text_is(t, "}") || tok_text_is(t, ")") || tok_text_is(t, "]")) {
                if (depth == 0 && tok_text_is(t, "}")) {
                    if (any)
                        count++;
                    return count;
                }
                depth--;
                if (depth < 0)
                    return -1;
                any = 1;
            } else if (tok_text_is(t, ",") && depth == 0) {
                count++;
                any = 0;
            } else {
                any = 1;
            }
        } else {
            any = 1;
        }
        pos++;
    }
    return -1;
}

static int parse_local_init_rec(cc_t *cc, type_t *ty, node_t *base, int line,
                                node_t **head, node_t **tail);
static int parse_global_init_rec(cc_t *cc, symbol_t *sym, type_t *ty, int base_off, int line);
static void parse_global_initializer(cc_t *cc, symbol_t *sym, node_t *init, int line);

static int parse_local_string_assign(cc_t *cc, type_t *ty, node_t *base, int str_id,
                                     int line, node_t **head, node_t **tail)
{
    int slen = cc->strings[str_id].len;
    if (ty->array_len >= 0 && slen > ty->array_len) {
        cc_error(cc, line, "string initializer is too long for array");
        return -1;
    }
    for (int i = 0; i <= slen && i < ty->array_len; i++) {
        int ch = (i < slen) ? (unsigned char)cc->strings[str_id].data[i] : 0;
        node_t *idx = new_num(cc, i, line);
        node_t *add = new_binary(cc, ND_ADD, base, idx, line);
        if (add == NULL) return -1;
        node_t *d = new_node(cc, ND_DEREF, line);
        if (d == NULL) return -1;
        d->lhs = add;
        d->ty = &ty_char_s;
        node_t *rhs = new_num(cc, ch, line);
        node_t *as = new_node(cc, ND_ASSIGN, line);
        if (as == NULL) return -1;
        as->lhs = d;
        as->rhs = rhs;
        as->op = OP_NONE;
        as->ty = &ty_char_s;
        node_t *st = new_node(cc, ND_EXPR_STMT, line);
        if (st == NULL) return -1;
        st->lhs = as;
        append_stmt(head, tail, st);
    }
    return 0;
}

static int parse_local_init_rec(cc_t *cc, type_t *ty, node_t *base, int line,
                                node_t **head, node_t **tail)
{
    if (consume_punct(cc, "{")) {
        if (ty->kind == TY_ARRAY) {
            if (ty->array_len < 0) {
                cc_error(cc, line, "incomplete array initializer");
                return -1;
            }
            int i = 0;
            while (!is_punct(cc, "}") && peek(cc)->kind != TK_EOF) {
                bool designated = false;
                if (is_punct(cc, "[")) {
                    advance(cc);
                    node_t *ie = parse_cond(cc);
                    int64_t iv = 0;
                    if (ie == NULL || !eval_const(ie, &iv) || iv < 0 || iv >= ty->array_len) {
                        cc_error(cc, line, "bad array designator");
                        return -1;
                    }
                    if (!expect_punct(cc, "]") || !expect_punct(cc, "="))
                        return -1;
                    i = (int)iv;
                    designated = true;
                }
                if (i < 0 || i >= ty->array_len) {
                    if (designated) { cc_error(cc, line, "array designator out of range"); return -1; }
                    break;
                }
                node_t *idx = new_num(cc, i, line);
                node_t *add = new_binary(cc, ND_ADD, base, idx, line);
                if (add == NULL) return -1;
                node_t *d = new_node(cc, ND_DEREF, line);
                if (d == NULL) return -1;
                d->lhs = add;
                d->ty = ty->base;
                if (parse_local_init_rec(cc, ty->base, d, line, head, tail) != 0)
                    return -1;
                i++;
                if (consume_punct(cc, ","))
                    continue;
                break;
            }
            (void)consume_punct(cc, ",");
            if (!expect_punct(cc, "}"))
                return -1;
            return 0;
        }
        if (ty->kind == TY_STRUCT) {
            member_t *m = ty->members;
            while (!is_punct(cc, "}") && peek(cc)->kind != TK_EOF) {
                if (is_punct(cc, ".")) {
                    advance(cc);
                    token_t *mt = peek(cc);
                    if (mt->kind != TK_IDENT) {
                        cc_error(cc, line, "expected field designator");
                        return -1;
                    }
                    char fname[128];
                    int fn = mt->len < 127 ? mt->len : 127;
                    for (int k = 0; k < fn; k++) fname[k] = mt->start[k];
                    fname[fn] = 0;
                    advance(cc);
                    member_t *found = find_member(ty, fname);
                    if (found == NULL) {
                        cc_error(cc, line, "unknown field designator");
                        return -1;
                    }
                    if (!expect_punct(cc, "=")) return -1;
                    m = found;
                }
                if (m == NULL) break;
                node_t *mem = new_node(cc, ND_MEMBER, line);
                if (mem == NULL) return -1;
                mem->lhs = base;
                mem->ty = m->ty;
                mem->ival = m->offset;
                mem->bit_width = m->bit_width;
                mem->bit_offset = m->bit_offset;
                if (parse_local_init_rec(cc, m->ty, mem, line, head, tail) != 0)
                    return -1;
                m = m->next;
                if (consume_punct(cc, ","))
                    continue;
                break;
            }
            (void)consume_punct(cc, ",");
            if (!expect_punct(cc, "}"))
                return -1;
            return 0;
        }
        node_t *expr = parse_assign(cc);
        if (expr == NULL) return -1;
        check_cap_conv(cc, ty, expr->ty, line,
                       "initializer converts capability to non-capability or vice versa");
        if (cc->err) return -1;
        node_t *as = new_node(cc, ND_ASSIGN, line);
        if (as == NULL) return -1;
        as->lhs = base;
        as->rhs = expr;
        as->op = OP_NONE;
        as->ty = ty;
        node_t *st = new_node(cc, ND_EXPR_STMT, line);
        if (st == NULL) return -1;
        st->lhs = as;
        append_stmt(head, tail, st);
        (void)consume_punct(cc, ",");
        if (!expect_punct(cc, "}"))
            return -1;
        return 0;
    }

    node_t *expr = parse_assign(cc);
    if (expr == NULL) return -1;
    check_cap_conv(cc, ty, expr->ty, line,
                   "initializer converts capability to non-capability or vice versa");
    if (cc->err) return -1;
    if (ty->kind == TY_ARRAY && ty->base->kind == TY_CHAR && expr->kind == ND_STR) {
        if (ty->array_len < 0) {
            cc_error(cc, line, "incomplete array initializer");
            return -1;
        }
        return parse_local_string_assign(cc, ty, base, expr->str_id, line, head, tail);
    }
    if (ty->kind == TY_ARRAY || ty->kind == TY_STRUCT) {
        cc_error(cc, line, "aggregate initializer needs braces");
        return -1;
    }
    node_t *as = new_node(cc, ND_ASSIGN, line);
    if (as == NULL) return -1;
    as->lhs = base;
    as->rhs = expr;
    as->op = OP_NONE;
    as->ty = ty;
    node_t *st = new_node(cc, ND_EXPR_STMT, line);
    if (st == NULL) return -1;
    st->lhs = as;
    append_stmt(head, tail, st);
    return 0;
}

static node_t *parse_decl_stmt(cc_t *cc)
{
    int line = peek(cc)->line;
    memset(&cc->pending_attr, 0, sizeof(cc->pending_attr));
    bool is_typedef = consume_kw(cc, "typedef");
    bool is_static = false;
    while (is_kw(cc, "static")) {
        is_static = true;
        advance(cc);
    }
    type_t *base0 = parse_base_type(cc);
    if (cc->err) return NULL;
    attr_info_t base_attr;
    base_attr = cc->pending_attr;
    if (is_punct(cc, ";")) {
        advance(cc);
        return new_node(cc, ND_NULL_STMT, line);
    }

    node_t *head = NULL;
    node_t *tail = NULL;

    for (;;) {
        cc->pending_attr = base_attr;
        type_t *t = parse_stars(cc, base0);
        char name[128];
        type_t *ty = parse_declarator(cc, t, name, sizeof(name), peek(cc)->line);
        if (ty == NULL) return NULL;
        attr_info_t attrs;
        attrs = cc->pending_attr;

        if (is_typedef) {
            if (add_typedef(cc, name, ty) != 0) return NULL;
            if (consume_punct(cc, ","))
                continue;
            if (!expect_punct(cc, ";"))
                return NULL;
            break;
        }

        memset(&cc->pending_attr, 0, sizeof(cc->pending_attr));
        node_t *init = NULL;
        bool list_init = false;
        if (consume_punct(cc, "=")) {
            if (is_punct(cc, "{")) {
                list_init = true;
            } else {
                init = parse_assign(cc);
                if (init == NULL) return NULL;
                check_cap_conv(cc, ty, init->ty, line,
                               "initializer converts capability to non-capability or vice versa");
                if (cc->err) return NULL;
            }
        }

        if (ty->kind == TY_ARRAY && ty->array_len < 0) {
            if (init != NULL && init->kind == ND_STR && ty->base->kind == TY_CHAR) {
                int slen = cc->strings[init->str_id].len;
                ty->array_len = slen + 1;
                ty->size = (size_t)ty->array_len;
            } else if (list_init) {
                int nitems = count_init_items(cc);
                if (nitems < 0) {
                    cc_error(cc, line, "bad array initializer");
                    return NULL;
                }
                ty->array_len = nitems;
                ty->size = ty->base->size * (size_t)nitems;
            } else {
                cc_error(cc, line, "incomplete array type needs string initializer");
                return NULL;
            }
        }

        if (init != NULL && init->kind == ND_STR && ty->kind == TY_ARRAY &&
            ty->base->kind == TY_CHAR) {
            int slen = cc->strings[init->str_id].len;
            if (ty->array_len >= 0 && slen > ty->array_len) {
                cc_error(cc, line, "string initializer is too long for array");
                return NULL;
            }
        }

        if (is_static) {
            char uname[160];
            int ul = 0;
            const char *prefix = "static_";
            while (prefix[ul] != 0) { uname[ul] = prefix[ul]; ul++; }
            char num[16];
            int v = cc->static_counter++;
            int nl = 0;
            if (v == 0) num[nl++] = '0';
            else {
                char rev[16];
                int rl = 0;
                while (v > 0 && rl < 15) { rev[rl++] = (char)('0' + v % 10); v /= 10; }
                while (rl > 0) num[nl++] = rev[--rl];
            }
            for (int i = 0; i < nl && ul < 150; i++) uname[ul++] = num[i];
            if (ul < 150) uname[ul++] = '_';
            for (int i = 0; name[i] != 0 && ul < 159; i++) uname[ul++] = name[i];
            uname[ul] = 0;

            symbol_t *gsym = add_global(cc, uname, ty, false, line);
            if (gsym == NULL) return NULL;
            gsym->ty = ty;
            gsym->is_func = false;
            gsym->defined = true;
            gsym->is_percore = (ty->addr_space == 256) ? 1 : 0;
            apply_symbol_attrs(cc, gsym, &attrs);
            if (list_init) {
                if (parse_global_init_rec(cc, gsym, ty, 0, line) != 0)
                    return NULL;
            } else {
                parse_global_initializer(cc, gsym, init, line);
                if (cc->err) return NULL;
            }

            symbol_t *alias = (symbol_t *)arena_alloc(cc, sizeof(symbol_t));
            if (alias == NULL) return NULL;
            alias->name = arena_strndup(cc, name, (int)strlen(name));
            if (alias->name == NULL) return NULL;
            alias->ty = ty;
            alias->is_local = false;
            alias->is_func = false;
            alias->gid = gsym->gid;
            alias->fid = -1;
            alias->is_percore = gsym->is_percore;
            alias->next = cc->scope ? cc->scope->syms : NULL;
            if (cc->scope != NULL)
                cc->scope->syms = alias;

            if (consume_punct(cc, ","))
                continue;
            if (!expect_punct(cc, ";"))
                return NULL;
            break;
        }

        if (ty->addr_space == 256) {
            cc_error(cc, line, "per-core storage must be at file scope or static");
            return NULL;
        }
        size_t lalign = attrs.aligned > 0 ? (size_t)attrs.aligned : 0;
        symbol_t *sym = declare_local_aligned(cc, name, ty, line, lalign);
        if (sym == NULL) return NULL;
        apply_symbol_attrs(cc, sym, &attrs);

        if (list_init) {
            node_t *vd = new_node(cc, ND_VARDECL, line);
            if (vd == NULL) return NULL;
            vd->sym = sym;
            vd->ty = ty;
            vd->lhs = NULL;
            append_stmt(&head, &tail, vd);
            node_t *base = new_node(cc, ND_VAR, line);
            if (base == NULL) return NULL;
            base->sym = sym;
            base->ty = ty;
            if (parse_local_init_rec(cc, ty, base, line, &head, &tail) != 0)
                return NULL;
        } else if (init != NULL && init->kind == ND_STR && ty->kind == TY_ARRAY &&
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
            for (int i = 0; i <= slen && i < ty->array_len; i++) {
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

static node_t *parse_static_assert(cc_t *cc)
{
    int line = peek(cc)->line;
    advance(cc); // _Static_assert
    if (!expect_punct(cc, "("))
        return NULL;
    node_t *e = parse_assign(cc);
    if (e == NULL)
        return NULL;
    int64_t v = 0;
    if (!eval_const(e, &v)) {
        cc_error(cc, line, "static assertion requires constant expression");
        return NULL;
    }
    if (consume_punct(cc, ",")) {
        if (peek(cc)->kind == TK_STR)
            advance(cc);
    }
    if (!expect_punct(cc, ")") || !expect_punct(cc, ";"))
        return NULL;
    if (v == 0) {
        cc_error(cc, line, "static assertion failed");
        return NULL;
    }
    return new_node(cc, ND_NULL_STMT, line);
}

static void check_discarded_must_check(cc_t *cc, node_t *e, int line)
{
    if (e == NULL || cc->err)
        return;
    if (e->kind == ND_CALL && e->sym != NULL && e->sym->must_check) {
        cc_error(cc, line, "ignored return value of __must_check function");
        return;
    }
    if (e->kind == ND_COMMA) {
        check_discarded_must_check(cc, e->lhs, line);
        check_discarded_must_check(cc, e->rhs, line);
    }
}

static node_t *parse_stmt(cc_t *cc)
{
    int line = peek(cc)->line;
    if (is_punct(cc, "{"))
        return parse_block(cc);

    if (is_kw(cc, "_Static_assert") || is_kw(cc, "static_assert"))
        return parse_static_assert(cc);

    if (is_kw(cc, "typedef") || is_type_start(cc))
        return parse_decl_stmt(cc);

    if (consume_kw(cc, "switch")) {
        if (!expect_punct(cc, "(")) return NULL;
        node_t *c = parse_expr(cc);
        if (c == NULL) return NULL;
        if (!expect_punct(cc, ")")) return NULL;
        cc->switch_depth++;
        node_t *b = parse_stmt(cc);
        cc->switch_depth--;
        if (b == NULL) return NULL;
        node_t *n = new_node(cc, ND_SWITCH, line);
        n->cond = c;
        n->body = b;
        return n;
    }

    if (consume_kw(cc, "case")) {
        if (cc->switch_depth <= 0) {
            cc_error(cc, line, "case outside switch");
            return NULL;
        }
        node_t *e = parse_cond(cc);
        if (e == NULL) return NULL;
        int64_t v = 0;
        if (!eval_const(e, &v)) {
            cc_error(cc, line, "case value must be constant");
            return NULL;
        }
        if (!expect_punct(cc, ":")) return NULL;
        node_t *st = parse_stmt(cc);
        if (st == NULL) return NULL;
        node_t *n = new_node(cc, ND_CASE, line);
        n->ival = v;
        n->str_id = 0;
        n->lhs = st;
        return n;
    }

    if (consume_kw(cc, "default")) {
        if (cc->switch_depth <= 0) {
            cc_error(cc, line, "default outside switch");
            return NULL;
        }
        if (!expect_punct(cc, ":")) return NULL;
        node_t *st = parse_stmt(cc);
        if (st == NULL) return NULL;
        node_t *n = new_node(cc, ND_CASE, line);
        n->str_id = 1;
        n->lhs = st;
        return n;
    }

    if (peek(cc)->kind == TK_IDENT && peek_n(cc, 1)->kind == TK_PUNCT &&
        tok_text_is(peek_n(cc, 1), ":")) {
        token_t *lt = peek(cc);
        char name[128];
        int n = lt->len < 127 ? lt->len : 127;
        for (int i = 0; i < n; i++) name[i] = lt->start[i];
        name[n] = 0;
        advance(cc);
        advance(cc); // ':'
        node_t *st = parse_stmt(cc);
        if (st == NULL) return NULL;
        node_t *ln = new_node(cc, ND_LABEL, line);
        if (ln == NULL) return NULL;
        ln->label_name = arena_strndup(cc, name, (int)strlen(name));
        ln->lhs = st;
        return ln;
    }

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

    if (consume_kw(cc, "do")) {
        node_t *b = parse_stmt(cc);
        if (b == NULL) return NULL;
        if (!consume_kw(cc, "while")) {
            cc_error(cc, line, "expected while after do body");
            return NULL;
        }
        if (!expect_punct(cc, "(")) return NULL;
        node_t *c = parse_expr(cc);
        if (c == NULL) return NULL;
        if (!expect_punct(cc, ")")) return NULL;
        if (!expect_punct(cc, ";")) return NULL;
        node_t *n = new_node(cc, ND_DO_WHILE, line);
        n->body = b;
        n->cond = c;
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

    if (consume_kw(cc, "goto")) {
        token_t *lt = peek(cc);
        if (lt->kind != TK_IDENT) {
            cc_error(cc, line, "expected label name after goto");
            return NULL;
        }
        char name[128];
        int n = lt->len < 127 ? lt->len : 127;
        for (int i = 0; i < n; i++) name[i] = lt->start[i];
        name[n] = 0;
        advance(cc);
        if (!expect_punct(cc, ";")) return NULL;
        node_t *gn = new_node(cc, ND_GOTO, line);
        if (gn == NULL) return NULL;
        gn->label_name = arena_strndup(cc, name, (int)strlen(name));
        return gn;
    }

    if (consume_kw(cc, "return")) {
        node_t *n = new_node(cc, ND_RETURN, line);
        if (!is_punct(cc, ";")) {
            n->lhs = parse_expr(cc);
            if (n->lhs == NULL) return NULL;
            if (cc->cur_func >= 0 && cc->cur_func < cc->nfuncs) {
                type_t *rt = cc->funcs[cc->cur_func].sym->ty;
                check_cap_conv(cc, rt, n->lhs->ty, line,
                               "return converts capability to non-capability or vice versa");
                if (cc->err) return NULL;
            }
        } else if (cc->cur_func >= 0 && cc->cur_func < cc->nfuncs) {
            type_t *rt = cc->funcs[cc->cur_func].sym->ty;
            if (type_is_cap(rt)) {
                cc_error(cc, line, "capability-returning function must return a capability");
                return NULL;
            }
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
    check_discarded_must_check(cc, e, line);
    if (cc->err) return NULL;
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
        if (n->ty != NULL) {
            bool uns = n->ty->is_unsigned != 0;
            if (n->ty->size == 1)
                *out = uns ? (int64_t)(uint8_t)a : (int64_t)(int8_t)a;
            else if (n->ty->size == 2)
                *out = uns ? (int64_t)(uint16_t)a : (int64_t)(int16_t)a;
            else if (n->ty->size == 4)
                *out = uns ? (int64_t)(uint32_t)a : (int64_t)(int32_t)a;
            else
                *out = a;
        } else {
            *out = a;
        }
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
        case ND_DIV:
            if (b == 0) return false;
            if (a == (int64_t)((uint64_t)1 << 63) && b == -1) return false;
            *out = a / b;
            return true;
        case ND_MOD:
            if (b == 0) return false;
            if (a == (int64_t)((uint64_t)1 << 63) && b == -1) return false;
            *out = a % b;
            return true;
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
        case ND_SHL:
            if (b < 0 || b >= 64) return false;
            *out = (int64_t)((uint64_t)a << (unsigned)b);
            return true;
        case ND_SHR:
            if (b < 0 || b >= 64) return false;
            *out = a >> b;
            return true;
        default: return false;
        }
    }
    return false;
}

static int parse_global_init_leaf(cc_t *cc, symbol_t *sym, type_t *ty, int off,
                                  node_t *expr, int line)
{
    if (expr == NULL) return -1;
    check_cap_conv(cc, ty, expr->ty, line,
                   "global initializer converts capability to non-capability or vice versa");
    if (cc->err) return -1;
    if (expr->kind == ND_VAR && expr->sym != NULL && expr->sym->is_func) {
        if (ty->kind == TY_PTR)
            return add_ginit(cc, sym, off, 4, 8, (int64_t)expr->sym->fid, 0);
        cc_error(cc, line, "invalid function address initializer");
        return -1;
    }
    if (expr->kind == ND_STR) {
        int id = expr->str_id;
        if (ty->kind == TY_PTR) {
            return add_ginit(cc, sym, off, 2, 8, 0, id);
        }
        if (ty->kind == TY_ARRAY && ty->base->kind == TY_CHAR) {
            int slen = cc->strings[id].len;
            if (ty->array_len < 0) {
                ty->array_len = slen + 1;
                ty->size = (size_t)(slen + 1);
            } else if (slen > ty->array_len) {
                cc_error(cc, line, "string initializer is too long for array");
                return -1;
            }
            int sz = (int)ty->size;
            return add_ginit(cc, sym, off, 3, sz, 0, id);
        }
        cc_error(cc, line, "invalid string initializer");
        return -1;
    }
    if (ty->kind == TY_ARRAY || ty->kind == TY_STRUCT) {
        cc_error(cc, line, "aggregate initializer needs braces");
        return -1;
    }
    int64_t v = 0;
    if (!eval_const(expr, &v)) {
        cc_error(cc, line, "global initializer is not constant");
        return -1;
    }
    if (ty->is_bool)
        v = (v != 0) ? 1 : 0;
    return add_ginit(cc, sym, off, 1, (int)ty->size, v, 0);
}

static int parse_global_init_rec(cc_t *cc, symbol_t *sym, type_t *ty, int base_off, int line)
{
    if (consume_punct(cc, "{")) {
        if (ty->kind == TY_ARRAY) {
            if (ty->array_len < 0) {
                cc_error(cc, line, "incomplete global array initializer");
                return -1;
            }
            int i = 0;
            while (!is_punct(cc, "}") && peek(cc)->kind != TK_EOF) {
                bool designated = false;
                if (is_punct(cc, "[")) {
                    advance(cc);
                    node_t *ie = parse_cond(cc);
                    int64_t iv = 0;
                    if (ie == NULL || !eval_const(ie, &iv) || iv < 0 || iv >= ty->array_len) {
                        cc_error(cc, line, "bad array designator");
                        return -1;
                    }
                    if (!expect_punct(cc, "]") || !expect_punct(cc, "="))
                        return -1;
                    i = (int)iv;
                    designated = true;
                }
                if (i < 0 || i >= ty->array_len) {
                    if (designated) { cc_error(cc, line, "array designator out of range"); return -1; }
                    break;
                }
                if (parse_global_init_rec(cc, sym, ty->base,
                                          base_off + i * (int)ty->base->size, line) != 0)
                    return -1;
                i++;
                if (consume_punct(cc, ","))
                    continue;
                break;
            }
            (void)consume_punct(cc, ",");
            if (!expect_punct(cc, "}"))
                return -1;
            return 0;
        }
        if (ty->kind == TY_STRUCT) {
            member_t *m = ty->members;
            while (!is_punct(cc, "}") && peek(cc)->kind != TK_EOF) {
                if (is_punct(cc, ".")) {
                    advance(cc);
                    token_t *mt = peek(cc);
                    if (mt->kind != TK_IDENT) {
                        cc_error(cc, line, "expected field designator");
                        return -1;
                    }
                    char fname[128];
                    int fn = mt->len < 127 ? mt->len : 127;
                    for (int k = 0; k < fn; k++) fname[k] = mt->start[k];
                    fname[fn] = 0;
                    advance(cc);
                    member_t *found = find_member(ty, fname);
                    if (found == NULL) {
                        cc_error(cc, line, "unknown field designator");
                        return -1;
                    }
                    if (!expect_punct(cc, "=")) return -1;
                    m = found;
                }
                if (m == NULL) break;
                if (m->bit_width > 0) {
                    node_t *expr = parse_assign(cc);
                    int64_t v = 0;
                    if (expr == NULL || !eval_const(expr, &v)) {
                        cc_error(cc, line, "bitfield initializer is not constant");
                        return -1;
                    }
                    if (add_ginit(cc, sym, base_off + m->offset, 5,
                                  (int)m->ty->size, v, 0) != 0)
                        return -1;
                    sym->ginit_tail->bit_width = m->bit_width;
                    sym->ginit_tail->bit_offset = m->bit_offset;
                } else if (parse_global_init_rec(cc, sym, m->ty,
                                                 base_off + m->offset, line) != 0) {
                    return -1;
                }
                m = m->next;
                if (consume_punct(cc, ","))
                    continue;
                break;
            }
            (void)consume_punct(cc, ",");
            if (!expect_punct(cc, "}"))
                return -1;
            return 0;
        }
        node_t *expr = parse_assign(cc);
        if (expr == NULL) return -1;
        if (parse_global_init_leaf(cc, sym, ty, base_off, expr, line) != 0)
            return -1;
        (void)consume_punct(cc, ",");
        if (!expect_punct(cc, "}"))
            return -1;
        return 0;
    }
    node_t *expr = parse_assign(cc);
    if (expr == NULL) return -1;
    return parse_global_init_leaf(cc, sym, ty, base_off, expr, line);
}

static void parse_global_initializer(cc_t *cc, symbol_t *sym, node_t *init, int line)
{
    if (init == NULL) {
        sym->init_kind = 0;
        return;
    }
    if (sym->ty->kind == TY_STRUCT) {
        cc_error(cc, line, "struct global initializer unsupported");
        return;
    }
    if (init->kind == ND_VAR && init->sym != NULL && init->sym->is_func) {
        if (sym->ty->kind == TY_PTR) {
            sym->init_kind = 0;
            add_ginit(cc, sym, 0, 4, 8, (int64_t)init->sym->fid, 0);
            return;
        }
        cc_error(cc, line, "invalid function address initializer");
        return;
    }
    if (init->kind == ND_STR) {
        int id = init->str_id;
        if (sym->ty->kind == TY_ARRAY && sym->ty->base->kind == TY_CHAR) {
            int slen = cc->strings[id].len;
            if (sym->ty->array_len < 0) {
                sym->ty->array_len = slen + 1;
                sym->ty->size = (size_t)(slen + 1);
            } else if (slen > sym->ty->array_len) {
                cc_error(cc, line, "string initializer is too long for array");
                return;
            }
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
    sym->init_val = (sym->ty->is_bool && v != 0) ? 1 : v;
}

static void parse_function(cc_t *cc, type_t *ret_ty, char *name, int line,
                           attr_info_t *attrs)
{
    symbol_t *fsym = find_or_create_func(cc, name, line);
    if (fsym == NULL) return;
    bool was_defined = fsym->defined;
    if (!was_defined)
        fsym->ty = ret_ty;
    fsym->is_func = true;
    int fid = fsym->fid;
    func_t *fn = &cc->funcs[fid];
    if (was_defined) {
        // A later prototype is legal C; consume its parameter list without
        // disturbing the existing definition's metadata.
        if (!expect_punct(cc, "(")) return;
        int depth = 1;
        while (depth > 0 && peek(cc)->kind != TK_EOF) {
            if (is_punct(cc, "(")) { depth++; advance(cc); }
            else if (is_punct(cc, ")")) { depth--; advance(cc); }
            else advance(cc);
        }
        if (depth != 0) {
            cc_error(cc, line, "unterminated function prototype");
            return;
        }
        if (attrs != NULL)
            parse_attributes(cc, attrs);
        apply_symbol_attrs(cc, fsym, attrs);
        if (consume_punct(cc, ";"))
            return;
        cc_error(cc, line, "duplicate function definition");
        return;
    }
    fn->sym = fsym;
    fn->nparams = 0;
    fn->defined = false;
    fsym->defined = false;

    cc->cur_func = fid;
    // Reserve the slot at -8(%rbp) for the stack canary; locals start below it.
    cc->local_offset = 8;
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
                memset(&cc->pending_attr, 0, sizeof(cc->pending_attr));
                type_t *pty = parse_type(cc);
                if (cc->err) return;
                char pname[128];
                type_t *decl = NULL;
                if ((peek(cc)->kind == TK_PUNCT && tok_text_is(peek(cc), ",")) ||
                    (peek(cc)->kind == TK_PUNCT && tok_text_is(peek(cc), ")"))) {
                    pname[0] = '_'; pname[1] = 'p'; pname[2] = (char)('0' + (fn->nparams % 10)); pname[3] = 0;
                    decl = pty;
                } else {
                    decl = parse_declarator(cc, pty, pname, sizeof(pname), peek(cc)->line);
                }
                if (decl == NULL) return;
                if (decl->kind == TY_ARRAY)
                    decl = ptr_to(cc, decl->base);
                symbol_t *psym = declare_local(cc, pname, decl, line);
                if (psym == NULL) return;
                if (fn->nparams >= 16) {
                    cc_error(cc, line, "too many parameters (max 16)");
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

    if (attrs != NULL)
        parse_attributes(cc, attrs);
    apply_symbol_attrs(cc, fsym, attrs);
    if (consume_punct(cc, ";")) {
        // prototype only; mark undefined so calls still resolve by symbol
        fn->defined = false;
        fsym->defined = false;
        pop_scope(cc);
        cc->scope = NULL;
        return;
    }

    fn->defined = true;
    fsym->defined = true;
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
        if (is_kw(cc, "_Static_assert") || is_kw(cc, "static_assert")) {
            if (parse_static_assert(cc) == NULL) return -1;
            continue;
        }
        memset(&cc->pending_attr, 0, sizeof(cc->pending_attr));
        bool is_typedef = consume_kw(cc, "typedef");
        type_t *base0 = parse_base_type(cc);
        if (cc->err) return -1;
        attr_info_t base_attr;
    base_attr = cc->pending_attr;
        if (is_punct(cc, ";")) {
            // bare tag/enum definition: struct Foo { ... }; enum E { ... };
            advance(cc);
            continue;
        }
        cc->pending_attr = base_attr;
        type_t *t = parse_stars(cc, base0);
        char name[128];
        type_t *ty = parse_declarator(cc, t, name, sizeof(name), line);
        if (ty == NULL) return -1;
        attr_info_t attrs;
        attrs = cc->pending_attr;

        if (is_typedef) {
            if (add_typedef(cc, name, ty) != 0) return -1;
            while (consume_punct(cc, ",")) {
                cc->pending_attr = base_attr;
                t = parse_stars(cc, base0);
                ty = parse_declarator(cc, t, name, sizeof(name), peek(cc)->line);
                if (ty == NULL) return -1;
                if (add_typedef(cc, name, ty) != 0) return -1;
            }
            if (!expect_punct(cc, ";"))
                return -1;
            continue;
        }

        if (is_punct(cc, "(")) {
            parse_function(cc, ty, name, line, &attrs);
            if (cc->err) return -1;
            continue;
        }

        // global variable declaration list
        for (;;) {
            memset(&cc->pending_attr, 0, sizeof(cc->pending_attr));
            node_t *init = NULL;
            bool list_init = false;
            if (consume_punct(cc, "=")) {
                if (is_punct(cc, "{")) {
                    list_init = true;
                } else {
                    init = parse_assign(cc);
                    if (init == NULL) return -1;
                    check_cap_conv(cc, ty, init->ty, line,
                                   "global initializer converts capability to non-capability or vice versa");
                    if (cc->err) return -1;
                }
            }
            symbol_t *sym = find_or_create_global(cc, name, line);
            if (sym == NULL) return -1;
            if (ty->kind == TY_ARRAY && ty->array_len < 0 && list_init) {
                int nitems = count_init_items(cc);
                if (nitems < 0) {
                    cc_error(cc, line, "bad array initializer");
                    return -1;
                }
                ty->array_len = nitems;
                ty->size = ty->base->size * (size_t)nitems;
            }
            sym->ty = ty;
            sym->is_func = false;
            sym->defined = true;
            sym->is_percore = (ty->addr_space == 256) ? 1 : 0;
            apply_symbol_attrs(cc, sym, &attrs);
            if (list_init) {
                if (parse_global_init_rec(cc, sym, ty, 0, line) != 0)
                    return -1;
            } else {
                parse_global_initializer(cc, sym, init, line);
            }
            if (cc->err) return -1;

            if (consume_punct(cc, ",")) {
                cc->pending_attr = base_attr;
                t = parse_stars(cc, base0);
                ty = parse_declarator(cc, t, name, sizeof(name), peek(cc)->line);
                if (ty == NULL) return -1;
                attrs = cc->pending_attr;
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

static void emit_push_rax(cc_t *cc) { emit8(cc, 0x50); cc->stack_depth += 8; }
static void emit_pop_rax(cc_t *cc) { emit8(cc, 0x58); cc->stack_depth -= 8; }
static void emit_pop_rcx(cc_t *cc) { emit8(cc, 0x59); cc->stack_depth -= 8; }
static void emit_pop_rdx(cc_t *cc) { emit8(cc, 0x5A); cc->stack_depth -= 8; }
static void emit_sub_rsp(cc_t *cc, int bytes)
{
    if (bytes <= 0)
        return;
    if (bytes <= 127) {
        emit8(cc, 0x48); emit8(cc, 0x83); emit8(cc, 0xEC); emit8(cc, (uint8_t)bytes);
    } else {
        emit8(cc, 0x48); emit8(cc, 0x81); emit8(cc, 0xEC); emit32(cc, (uint32_t)bytes);
    }
    cc->stack_depth += bytes;
}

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

static void emit_load_rax_rbp(cc_t *cc, int disp)
{
    emit8(cc, 0x48); emit8(cc, 0x8B); emit8(cc, 0x85);
    emit32(cc, (uint32_t)disp);
}

static void emit_load_rax_rsp_disp(cc_t *cc, int disp)
{
    emit8(cc, 0x48); emit8(cc, 0x8B); emit8(cc, 0x84); emit8(cc, 0x24);
    emit32(cc, (uint32_t)disp);
}

static void emit_add_rsp(cc_t *cc, int bytes)
{
    if (bytes <= 0)
        return;
    if (bytes <= 127) {
        emit8(cc, 0x48); emit8(cc, 0x83); emit8(cc, 0xC4); emit8(cc, (uint8_t)bytes);
    } else {
        emit8(cc, 0x48); emit8(cc, 0x81); emit8(cc, 0xC4); emit32(cc, (uint32_t)bytes);
    }
    cc->stack_depth -= bytes;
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
    bool uns = ty && ty->is_unsigned;
    if (ty && ty->addr_space == 256)
        emit8(cc, 0x65); // GS-relative per-core / TLS access
    if (sz == 1) {
        emit8(cc, 0x48); emit8(cc, 0x0F); emit8(cc, uns ? 0xB6 : 0xBE); emit8(cc, 0x00); // movzbq/movsbq
    } else if (sz == 2) {
        emit8(cc, 0x48); emit8(cc, 0x0F); emit8(cc, uns ? 0xB7 : 0xBF); emit8(cc, 0x00); // movzwq/movswq
    } else if (sz == 4) {
        if (uns) {
            emit8(cc, 0x8B); emit8(cc, 0x00); // mov eax,(%rax) zero-extends
        } else {
            emit8(cc, 0x48); emit8(cc, 0x63); emit8(cc, 0x00); // movslq
        }
    } else {
        emit8(cc, 0x48); emit8(cc, 0x8B); emit8(cc, 0x00);
    }
}

static void emit_store_rax_to_rcx(cc_t *cc, type_t *ty)
{
    size_t sz = ty ? ty->size : 8;
    if (ty && ty->addr_space == 256)
        emit8(cc, 0x65); // GS-relative per-core / TLS access
    if (sz == 1) {
        emit8(cc, 0x88); emit8(cc, 0x01); // mov %al,(%rcx)
    } else if (sz == 2) {
        emit8(cc, 0x66); emit8(cc, 0x89); emit8(cc, 0x01); // mov %ax,(%rcx)
    } else if (sz == 4) {
        emit8(cc, 0x89); emit8(cc, 0x01); // mov %eax,(%rcx)
    } else {
        emit8(cc, 0x48); emit8(cc, 0x89); emit8(cc, 0x01); // mov %rax,(%rcx)
    }
}

static int pow2_shift(size_t v)
{
    if (v == 0 || (v & (v - 1)) != 0)
        return -1;
    int sh = 0;
    while (v > 1) { v >>= 1; sh++; }
    return sh;
}

static void emit_scale_rcx(cc_t *cc, size_t elem_size)
{
    if (elem_size <= 1)
        return;
    int sh = pow2_shift(elem_size);
    if (sh >= 0) {
        if (sh > 0) {
            emit8(cc, 0x48); emit8(cc, 0xC1); emit8(cc, 0xE1); emit8(cc, (uint8_t)sh);
        }
    } else {
        // imul rcx, rcx, imm32
        emit8(cc, 0x48); emit8(cc, 0x69); emit8(cc, 0xC9);
        emit32(cc, (uint32_t)elem_size);
    }
}

static void emit_scale_rax(cc_t *cc, size_t elem_size)
{
    if (elem_size <= 1)
        return;
    int sh = pow2_shift(elem_size);
    if (sh >= 0) {
        if (sh > 0) {
            emit8(cc, 0x48); emit8(cc, 0xC1); emit8(cc, 0xE0); emit8(cc, (uint8_t)sh);
        }
    } else {
        // imul rax, rax, imm32
        emit8(cc, 0x48); emit8(cc, 0x69); emit8(cc, 0xC0);
        emit32(cc, (uint32_t)elem_size);
    }
}

static void emit_unscale_rax(cc_t *cc, size_t elem_size)
{
    if (elem_size <= 1)
        return;
    int sh = pow2_shift(elem_size);
    if (sh >= 0) {
        if (sh > 0) {
            emit8(cc, 0x48); emit8(cc, 0xC1); emit8(cc, 0xF8); emit8(cc, (uint8_t)sh);
        }
    } else {
        // rcx = elem_size; cqo; idiv rcx
        emit_movabs_rcx_imm(cc, (uint64_t)elem_size);
        emit8(cc, 0x48); emit8(cc, 0x99);
        emit8(cc, 0x48); emit8(cc, 0xF7); emit8(cc, 0xF9);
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
    bool uns = (lty && lty->is_unsigned) || (rty && rty->is_unsigned);
    switch (kind) {
    case ND_MUL:
        emit8(cc, 0x48); emit8(cc, 0x0F); emit8(cc, 0xAF); emit8(cc, 0xC1); // imul rcx, rax
        break;
    case ND_DIV:
        if (uns) {
            emit8(cc, 0x31); emit8(cc, 0xD2); // xor edx,edx
            emit8(cc, 0x48); emit8(cc, 0xF7); emit8(cc, 0xF1); // div rcx
        } else {
            emit8(cc, 0x48); emit8(cc, 0x99); // cqo
            emit8(cc, 0x48); emit8(cc, 0xF7); emit8(cc, 0xF9); // idiv rcx
        }
        break;
    case ND_MOD:
        if (uns) {
            emit8(cc, 0x31); emit8(cc, 0xD2);
            emit8(cc, 0x48); emit8(cc, 0xF7); emit8(cc, 0xF1);
        } else {
            emit8(cc, 0x48); emit8(cc, 0x99);
            emit8(cc, 0x48); emit8(cc, 0xF7); emit8(cc, 0xF9);
        }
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
    case ND_SHR: {
        bool luns = (lty && lty->is_unsigned) != 0;
        emit8(cc, 0x48); emit8(cc, 0xD3); emit8(cc, luns ? 0xE8 : 0xF8); // shr/sar rax, cl
        break;
    }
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

static void emit_bool_normalize(cc_t *cc)
{
    emit8(cc, 0x48); emit8(cc, 0x85); emit8(cc, 0xC0); // test rax,rax
    emit8(cc, 0x0F); emit8(cc, 0x95); emit8(cc, 0xC0); // setne al
    emit8(cc, 0x48); emit8(cc, 0x0F); emit8(cc, 0xB6); emit8(cc, 0xC0); // movzbq al,rax
}

static void emit_bitfield_load(cc_t *cc, node_t *m)
{
    type_t uty; uty = *m->ty;
    uty.is_unsigned = 1;
    emit_load_from_rax(cc, &uty);
    if (m->bit_offset > 0) {
        emit8(cc, 0x48); emit8(cc, 0xC1); emit8(cc, 0xE8); emit8(cc, (uint8_t)m->bit_offset);
    }
    uint64_t mask = m->bit_width >= 64 ? ~(uint64_t)0 : (((uint64_t)1 << m->bit_width) - 1);
    emit_movabs_rcx_imm(cc, mask);
    emit8(cc, 0x48); emit8(cc, 0x21); emit8(cc, 0xC8); // and rcx, rax
    if (!m->ty->is_unsigned && m->bit_width < 64) {
        int sh = 64 - m->bit_width;
        emit8(cc, 0x48); emit8(cc, 0xC1); emit8(cc, 0xE0); emit8(cc, (uint8_t)sh);
        emit8(cc, 0x48); emit8(cc, 0xC1); emit8(cc, 0xF8); emit8(cc, (uint8_t)sh);
    }
}

// Address in rcx, value in rax; stores field and leaves masked value in rax.
static void emit_bitfield_store(cc_t *cc, node_t *m)
{
    uint64_t mask = m->bit_width >= 64 ? ~(uint64_t)0 : (((uint64_t)1 << m->bit_width) - 1);
    size_t ub = m->ty->size;
    uint64_t unit_mask = ub >= 8 ? ~(uint64_t)0 : (((uint64_t)1 << (ub * 8)) - 1);
    uint64_t clear_mask = (~(mask << m->bit_offset)) & unit_mask;
    emit8(cc, 0x49); emit8(cc, 0x89); emit8(cc, 0xC9); // mov r9, rcx (addr)
    emit_movabs_rcx_imm(cc, mask);
    emit8(cc, 0x48); emit8(cc, 0x21); emit8(cc, 0xC8); // and rcx, rax
    emit_push_rax(cc);
    if (m->bit_offset > 0) {
        emit8(cc, 0x48); emit8(cc, 0xC1); emit8(cc, 0xE0); emit8(cc, (uint8_t)m->bit_offset);
    }
    emit8(cc, 0x49); emit8(cc, 0x89); emit8(cc, 0xC0); // mov r8, rax
    emit_pop_rdx(cc); // masked result
    emit8(cc, 0x4C); emit8(cc, 0x89); emit8(cc, 0xC8); // mov rax, r9 (addr)
    type_t uty; uty = *m->ty;
    uty.is_unsigned = 1;
    emit_load_from_rax(cc, &uty);
    emit_movabs_rcx_imm(cc, clear_mask);
    emit8(cc, 0x48); emit8(cc, 0x21); emit8(cc, 0xC8); // and rcx, rax
    emit8(cc, 0x4C); emit8(cc, 0x09); emit8(cc, 0xC0); // or rax, r8
    emit8(cc, 0x4C); emit8(cc, 0x89); emit8(cc, 0xC9); // mov rcx, r9 (addr)
    emit_store_rax_to_rcx(cc, &uty);
    emit8(cc, 0x48); emit8(cc, 0x89); emit8(cc, 0xD0); // mov rax, rdx
}

static void gen_expr(cc_t *cc, node_t *n);
static void gen_stmt(cc_t *cc, node_t *n);
static void gen_vardecl(cc_t *cc, node_t *n);

static type_t *node_ptr_base_type(node_t *a)
{
    if (a != NULL && a->ty != NULL) {
        if ((a->ty->kind == TY_PTR || a->ty->kind == TY_ARRAY) &&
            a->ty->base != NULL)
            return a->ty->base;
    }
    return &ty_long_s;
}

static int node_ptr_size(node_t *a)
{
    type_t *t = node_ptr_base_type(a);
    if (t != NULL && (t->size == 1 || t->size == 2 || t->size == 4 || t->size == 8))
        return (int)t->size;
    return 8;
}

static int node_mem_order(node_t *a)
{
    int64_t v = 5;
    if (a != NULL && eval_const(a, &v)) {
        if (v < 0) v = 0;
        if (v > 5) v = 5;
        return (int)v;
    }
    return 5;
}

static void emit_mfence(cc_t *cc)
{
    emit8(cc, 0x0F); emit8(cc, 0xAE); emit8(cc, 0xF0);
}

static void emit_lfence(cc_t *cc)
{
    emit8(cc, 0x0F); emit8(cc, 0xAE); emit8(cc, 0xE8);
}

static void emit_sfence(cc_t *cc)
{
    emit8(cc, 0x0F); emit8(cc, 0xAE); emit8(cc, 0xF8);
}

static void emit_fence_load(cc_t *cc, int order)
{
    if (order == 5) emit_mfence(cc);
    else if (order >= 2) emit_lfence(cc);
}

static void emit_fence_store(cc_t *cc, int order)
{
    // x86-64 stores are release-ordered; seq_cst/acq_rel need a barrier after
    // the store to prevent a later load from passing it.
    if (order >= 4) emit_mfence(cc);
}

static void emit_thread_fence(cc_t *cc, int order)
{
    if (order <= 0) return;
    if (order == 1 || order == 2) emit_lfence(cc);
    else if (order == 3) emit_sfence(cc);
    else emit_mfence(cc);
}

// Normalize rax to the signedness/width of ty (matches cast/load behavior).
static void emit_normalize_rax(cc_t *cc, type_t *ty)
{
    if (ty == NULL || ty->kind == TY_VOID || ty->kind == TY_STRUCT ||
        ty->kind == TY_ARRAY || ty->kind == TY_FUNC)
        return;
    if (ty->is_bool) {
        emit_bool_normalize(cc);
        return;
    }
    bool uns = ty->is_unsigned != 0;
    if (ty->size == 1) {
        emit8(cc, 0x48); emit8(cc, 0x0F); emit8(cc, uns ? 0xB6 : 0xBE); emit8(cc, 0xC0);
    } else if (ty->size == 2) {
        emit8(cc, 0x48); emit8(cc, 0x0F); emit8(cc, uns ? 0xB7 : 0xBF); emit8(cc, 0xC0);
    } else if (ty->size == 4) {
        if (uns) {
            emit8(cc, 0x89); emit8(cc, 0xC0);
        } else {
            emit8(cc, 0x48); emit8(cc, 0x63); emit8(cc, 0xC0);
        }
    }
}

// rax = zero-extended load from [base+0]; rm=7 for rdi, rm=6 for rsi.
static void emit_atomic_load_reg(cc_t *cc, int size, int rm, int gs)
{
    if (gs) emit8(cc, 0x65);
    if (size == 1) {
        emit8(cc, 0x0F); emit8(cc, 0xB6); emit8(cc, (uint8_t)rm);
    } else if (size == 2) {
        emit8(cc, 0x0F); emit8(cc, 0xB7); emit8(cc, (uint8_t)rm);
    } else if (size == 4) {
        emit8(cc, 0x8B); emit8(cc, (uint8_t)rm);
    } else {
        emit8(cc, 0x48); emit8(cc, 0x8B); emit8(cc, (uint8_t)rm);
    }
}

// Store rax to [base+0] using size (used for compare-exchange failure update).
static void emit_atomic_store_reg(cc_t *cc, int size, int rm, int gs)
{
    if (gs) emit8(cc, 0x65);
    if (size == 1) {
        emit8(cc, 0x88); emit8(cc, (uint8_t)rm);
    } else if (size == 2) {
        emit8(cc, 0x66); emit8(cc, 0x89); emit8(cc, (uint8_t)rm);
    } else if (size == 4) {
        emit8(cc, 0x89); emit8(cc, (uint8_t)rm);
    } else {
        emit8(cc, 0x48); emit8(cc, 0x89); emit8(cc, (uint8_t)rm);
    }
}

// lock cmpxchg [rdi], rdx with the given width.
static void emit_cmpxchg_mem(cc_t *cc, int size, int gs)
{
    if (gs) emit8(cc, 0x65);
    emit8(cc, 0xF0);
    if (size == 2) emit8(cc, 0x66);
    if (size == 8) emit8(cc, 0x48);
    emit8(cc, 0x0F);
    emit8(cc, size == 1 ? 0xB0 : 0xB1);
    emit8(cc, 0x17); // ModRM: [rdi], rdx
}

// rdx = rdx OP rsi; op: 0 add, 1 sub, 2 and, 3 or, 4 xor.
static void emit_alu_reg_reg(cc_t *cc, int op, int size)
{
    uint8_t opcode = 0x01;
    if (op == 0) opcode = (size == 1) ? 0x00 : 0x01;
    else if (op == 1) opcode = (size == 1) ? 0x28 : 0x29;
    else if (op == 2) opcode = (size == 1) ? 0x20 : 0x21;
    else if (op == 3) opcode = (size == 1) ? 0x08 : 0x09;
    else if (op == 4) opcode = (size == 1) ? 0x30 : 0x31;
    if (size == 1) emit8(cc, 0x40);
    else if (size == 2) emit8(cc, 0x66);
    else if (size == 8) emit8(cc, 0x48);
    emit8(cc, opcode);
    emit8(cc, 0xF2); // mod=3, reg=rsi(6), rm=rdx(2)
}

// rax = rax OP rsi.
static void emit_alu_rax_rsi(cc_t *cc, int op, int size)
{
    uint8_t opcode = 0x01;
    if (op == 0) opcode = (size == 1) ? 0x00 : 0x01;
    else if (op == 1) opcode = (size == 1) ? 0x28 : 0x29;
    else if (op == 2) opcode = (size == 1) ? 0x20 : 0x21;
    else if (op == 3) opcode = (size == 1) ? 0x08 : 0x09;
    else if (op == 4) opcode = (size == 1) ? 0x30 : 0x31;
    if (size == 1) emit8(cc, 0x40);
    else if (size == 2) emit8(cc, 0x66);
    else if (size == 8) emit8(cc, 0x48);
    emit8(cc, opcode);
    emit8(cc, 0xF0); // mod=3, reg=rsi(6), rm=rax(0)
}

// Atomic read-modify-write returning old (or new) value in rax.
// op: 0 add, 1 sub, 2 and, 3 or, 4 xor, 5 exchange.
static void emit_atomic_rmw(cc_t *cc, node_t *n, int op, int return_new)
{
    int size = node_ptr_size(n->args[0]);
    int order = node_mem_order(n->args[2]);
    type_t *bt = node_ptr_base_type(n->args[0]);
    int gs = (bt != NULL && bt->addr_space == 256) ? 1 : 0;
    gen_expr(cc, n->args[0]);
    emit_push_rax(cc);
    gen_expr(cc, n->args[1]);
    emit_mov_rcx_rax(cc); // rcx = value
    emit_pop_rax(cc);     // rax = address
    emit8(cc, 0x48); emit8(cc, 0x89); emit8(cc, 0xC7); // mov rdi, rax
    emit8(cc, 0x48); emit8(cc, 0x89); emit8(cc, 0xCE); // mov rsi, rcx
    emit_atomic_load_reg(cc, size, 7, gs);
    int loop = new_label(cc);
    bind_label(cc, loop);
    if (op == 5) {
        emit8(cc, 0x48); emit8(cc, 0x89); emit8(cc, 0xF2); // mov rdx, rsi
    } else {
        emit8(cc, 0x48); emit8(cc, 0x89); emit8(cc, 0xC2); // mov rdx, rax
        emit_alu_reg_reg(cc, op, size);
    }
    emit_cmpxchg_mem(cc, size, gs);
    emit_jcc_label(cc, 0x85, loop);
    if (return_new && op != 5)
        emit_alu_rax_rsi(cc, op, size);
    emit_normalize_rax(cc, bt);
    if (order >= 4)
        emit_mfence(cc);
}

static void emit_atomic_cmpxchg(cc_t *cc, node_t *n)
{
    int size = node_ptr_size(n->args[0]);
    type_t *bt = node_ptr_base_type(n->args[0]);
    int gs = (bt != NULL && bt->addr_space == 256) ? 1 : 0;
    type_t *et = node_ptr_base_type(n->args[1]);
    int egs = (et != NULL && et->addr_space == 256) ? 1 : 0;
    gen_expr(cc, n->args[0]);
    emit_push_rax(cc);
    gen_expr(cc, n->args[1]);
    emit_push_rax(cc);
    gen_expr(cc, n->args[2]);
    emit_mov_rcx_rax(cc); // rcx = desired
    emit8(cc, 0x5E); cc->stack_depth -= 8; // pop rsi (expected pointer)
    emit8(cc, 0x5F); cc->stack_depth -= 8; // pop rdi (object pointer)
    emit8(cc, 0x48); emit8(cc, 0x89); emit8(cc, 0xCA); // mov rdx, rcx
    emit_atomic_load_reg(cc, size, 6, egs); // rax = *expected
    emit_cmpxchg_mem(cc, size, gs);
    int fail = new_label(cc);
    int done = new_label(cc);
    emit_jcc_label(cc, 0x85, fail);
    emit8(cc, 0xB8); emit32(cc, 1);
    emit_jmp_label(cc, done);
    bind_label(cc, fail);
    emit_atomic_store_reg(cc, size, 6, egs); // *expected = actual old value
    emit8(cc, 0x31); emit8(cc, 0xC0);
    bind_label(cc, done);
}

static void emit_sync_cas(cc_t *cc, node_t *n, int want_bool)
{
    int size = node_ptr_size(n->args[0]);
    type_t *bt = node_ptr_base_type(n->args[0]);
    int gs = (bt != NULL && bt->addr_space == 256) ? 1 : 0;
    gen_expr(cc, n->args[0]);
    emit_push_rax(cc);
    gen_expr(cc, n->args[1]);
    emit_push_rax(cc);
    gen_expr(cc, n->args[2]);
    emit_mov_rcx_rax(cc); // rcx = new
    emit_pop_rax(cc);     // rax = old compare value
    emit_pop_rdx(cc);     // rdx = pointer
    emit8(cc, 0x48); emit8(cc, 0x89); emit8(cc, 0xD7); // mov rdi, rdx
    emit8(cc, 0x48); emit8(cc, 0x89); emit8(cc, 0xCA); // mov rdx, rcx
    emit_cmpxchg_mem(cc, size, gs);
    if (want_bool) {
        emit8(cc, 0x0F); emit8(cc, 0x94); emit8(cc, 0xC0); // sete al
        emit8(cc, 0x48); emit8(cc, 0x0F); emit8(cc, 0xB6); emit8(cc, 0xC0);
    } else {
        emit_normalize_rax(cc, bt);
    }
}

// Copy ty->size bytes from (rax) to (rcx); clobbers rsi/rdi/rcx/rax.
static void emit_copy_struct(cc_t *cc, size_t size, int src_gs, int dst_gs)
{
    emit8(cc, 0x48); emit8(cc, 0x89); emit8(cc, 0xC6); // mov rsi, rax
    emit8(cc, 0x48); emit8(cc, 0x89); emit8(cc, 0xCF); // mov rdi, rcx
    emit8(cc, 0x48); emit8(cc, 0xB9); emit64(cc, (uint64_t)size); // mov rcx, size
    if (!src_gs && !dst_gs) {
        emit8(cc, 0xF3); emit8(cc, 0xA4); // rep movsb
        return;
    }
    int loop = new_label(cc);
    bind_label(cc, loop);
    if (src_gs) emit8(cc, 0x65);
    emit8(cc, 0x8A); emit8(cc, 0x06); // mov al, [rsi]
    if (dst_gs) emit8(cc, 0x65);
    emit8(cc, 0x88); emit8(cc, 0x07); // mov [rdi], al
    emit8(cc, 0x48); emit8(cc, 0xFF); emit8(cc, 0xC6); // inc rsi
    emit8(cc, 0x48); emit8(cc, 0xFF); emit8(cc, 0xC7); // inc rdi
    emit8(cc, 0x48); emit8(cc, 0xFF); emit8(cc, 0xC9); // dec rcx
    emit_jcc_label(cc, 0x85, loop);
}

static void gen_addr(cc_t *cc, node_t *n)
{
    if (n == NULL || cc->err)
        return;
    switch (n->kind) {
    case ND_VAR:
        if (n->sym->is_local) {
            emit_lea_rax_rbp(cc, -n->sym->offset);
        } else if (n->sym->is_percore) {
            emit_movabs_rax_fixup(cc, 5, n->sym->gid);
        } else {
            emit_movabs_rax_fixup(cc, 2, n->sym->gid);
        }
        return;
    case ND_DEREF:
        gen_expr(cc, n->lhs);
        return;
    case ND_MEMBER:
        gen_addr(cc, n->lhs);
        if (n->ival != 0) {
            emit_movabs_rcx_imm(cc, (uint64_t)n->ival);
            emit8(cc, 0x48); emit8(cc, 0x01); emit8(cc, 0xC8); // add rcx, rax
        }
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
            emit_movabs_rax_fixup(cc, 4, n->sym->fid);
            return;
        }
        if (n->sym->ty->kind == TY_ARRAY) {
            gen_addr(cc, n);
            return;
        }
        if (n->sym->ty->kind == TY_STRUCT) {
            cc_error(cc, n->line, "struct value unsupported");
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
        if (n->ty->kind == TY_STRUCT) {
            cc_error(cc, n->line, "struct value unsupported");
            return;
        }
        if (n->ty->kind != TY_ARRAY)
            emit_load_from_rax(cc, n->ty);
        return;
    case ND_MEMBER:
        if (n->ty->kind == TY_STRUCT) {
            cc_error(cc, n->line, "struct value unsupported");
            return;
        }
        gen_addr(cc, n);
        if (n->ty->kind == TY_ARRAY)
            return;
        if (n->bit_width > 0)
            emit_bitfield_load(cc, n);
        else
            emit_load_from_rax(cc, n->ty);
        return;
    case ND_CAST:
        gen_expr(cc, n->lhs);
        if (n->ty != NULL && n->ty->is_bool)
            emit_bool_normalize(cc);
        if (n->ty != NULL) {
            bool uns = n->ty->is_unsigned != 0;
            if (n->ty->size == 1) {
                emit8(cc, 0x48); emit8(cc, 0x0F); emit8(cc, uns ? 0xB6 : 0xBE); emit8(cc, 0xC0); // movzbq/movsbq al,rax
            } else if (n->ty->size == 2) {
                emit8(cc, 0x48); emit8(cc, 0x0F); emit8(cc, uns ? 0xB7 : 0xBF); emit8(cc, 0xC0); // movzwq/movswq ax,rax
            } else if (n->ty->size == 4) {
                if (uns) {
                    emit8(cc, 0x89); emit8(cc, 0xC0); // mov eax,eax zero-extends
                } else {
                    emit8(cc, 0x48); emit8(cc, 0x63); emit8(cc, 0xC0); // movslq eax,rax
                }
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
        bool uns = (n->lhs->ty && n->lhs->ty->is_unsigned) ||
                   (n->rhs->ty && n->rhs->ty->is_unsigned);
        uint8_t code = 0x94;
        if (n->kind == ND_NE) code = 0x95;
        else if (n->kind == ND_LT) code = uns ? 0x92 : 0x9C;
        else if (n->kind == ND_LE) code = uns ? 0x96 : 0x9E;
        else if (n->kind == ND_GT) code = uns ? 0x97 : 0x9F;
        else if (n->kind == ND_GE) code = uns ? 0x93 : 0x9D;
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
        if (n->lhs->kind == ND_MEMBER && n->lhs->bit_width > 0) {
            node_t *m = n->lhs;
            gen_addr(cc, m);
            emit_push_rax(cc);
            if (n->op == OP_NONE) {
                gen_expr(cc, n->rhs);
                emit_pop_rcx(cc);
                emit_bitfield_store(cc, m);
            } else {
                emit_bitfield_load(cc, m); // address still in rax
                emit_push_rax(cc);         // old value
                gen_expr(cc, n->rhs);
                emit_mov_rcx_rax(cc);
                emit_pop_rax(cc);          // old
                emit_binop(cc, compound_to_kind(n->op), m->ty, n->rhs->ty);
                emit_pop_rcx(cc);          // addr
                emit_bitfield_store(cc, m);
            }
            return;
        }
        if (n->lhs->ty->kind == TY_STRUCT) {
            gen_addr(cc, n->lhs);
            emit_push_rax(cc);
            gen_addr(cc, n->rhs);
            emit_pop_rcx(cc);
            emit_copy_struct(cc, n->lhs->ty->size,
                             n->rhs->ty->addr_space == 256,
                             n->lhs->ty->addr_space == 256);
            return;
        }
        gen_addr(cc, n->lhs);
        emit_push_rax(cc);
        if (n->op == OP_NONE) {
            gen_expr(cc, n->rhs);
            emit_normalize_rax(cc, n->lhs->ty);
            emit_pop_rcx(cc);
            emit_store_rax_to_rcx(cc, n->lhs->ty);
        } else {
            emit_load_from_rax(cc, n->lhs->ty);
            emit_push_rax(cc);
            gen_expr(cc, n->rhs);
            emit_mov_rcx_rax(cc);
            emit_pop_rax(cc);
            emit_binop(cc, compound_to_kind(n->op), n->lhs->ty, n->rhs->ty);
            emit_normalize_rax(cc, n->lhs->ty);
            emit_pop_rcx(cc);
            emit_store_rax_to_rcx(cc, n->lhs->ty);
        }
        return;
    }
    case ND_PREINC: case ND_PREDEC: case ND_POSTINC: case ND_POSTDEC: {
        bool inc = (n->kind == ND_PREINC || n->kind == ND_POSTINC);
        bool post = (n->kind == ND_POSTINC || n->kind == ND_POSTDEC);
        if (n->lhs->kind == ND_MEMBER && n->lhs->bit_width > 0) {
            node_t *m = n->lhs;
            gen_addr(cc, m);
            emit_push_rax(cc);
            emit_bitfield_load(cc, m); // address in rax
            // Keep old value in rdx across the store by saving on stack.
            // Compute new value in rax, then save old.
            emit_push_rax(cc); // old
            if (inc) {
                emit8(cc, 0x48); emit8(cc, 0x83); emit8(cc, 0xC0); emit8(cc, 0x01);
            } else {
                emit8(cc, 0x48); emit8(cc, 0x83); emit8(cc, 0xE8); emit8(cc, 0x01);
            }
            emit_pop_rdx(cc); // old
            emit_pop_rcx(cc); // addr
            if (post) {
                emit8(cc, 0x52); cc->stack_depth += 8; // push old
                emit_bitfield_store(cc, m);
                emit_pop_rax(cc); // return old
            } else {
                emit_bitfield_store(cc, m);
            }
            return;
        }
        gen_addr(cc, n->lhs);
        emit_push_rax(cc);
        emit_load_from_rax(cc, n->lhs->ty);
        emit_push_rax(cc);
        size_t step = 1;
        if (is_ptrish(n->lhs->ty)) {
            type_t *dt = decay_type(cc, n->lhs->ty);
            step = dt->base ? dt->base->size : 1;
        }
        if (inc) {
            if (step <= 127) {
                emit8(cc, 0x48); emit8(cc, 0x83); emit8(cc, 0xC0); emit8(cc, (uint8_t)step);
            } else {
                emit8(cc, 0x48); emit8(cc, 0x05); emit32(cc, (uint32_t)step); // add rax, imm32
            }
        } else {
            if (step <= 127) {
                emit8(cc, 0x48); emit8(cc, 0x83); emit8(cc, 0xE8); emit8(cc, (uint8_t)step);
            } else {
                emit8(cc, 0x48); emit8(cc, 0x2D); emit32(cc, (uint32_t)step); // sub rax, imm32
            }
        }
        emit_normalize_rax(cc, n->lhs->ty);
        emit_pop_rdx(cc); // old value
        emit_pop_rcx(cc); // address
        emit_store_rax_to_rcx(cc, n->lhs->ty);
        if (post)
            emit_mov_rdx_rax(cc);
        return;
    }
    case ND_CALL: {
        if (n->sym != NULL && n->sym->fid >= 0 && n->sym->fid < cc->nfuncs) {
            func_t *callee = &cc->funcs[n->sym->fid];
            for (int i = 0; i < n->nargs && i < callee->nparams; i++) {
                if (callee->params[i] == NULL)
                    continue;
                check_cap_conv(cc, callee->params[i]->ty, n->args[i]->ty, n->line,
                               "argument passes capability to non-capability or vice versa");
                if (cc->err)
                    return;
            }
        }
        func_t *callee = NULL;
        if (n->sym != NULL && n->sym->fid >= 0 && n->sym->fid < cc->nfuncs)
            callee = &cc->funcs[n->sym->fid];
        int nstack = n->nargs > 6 ? n->nargs - 6 : 0;
        int pad = (((cc->stack_depth / 8) + nstack) & 1) ? 8 : 0;
        if (pad)
            emit_sub_rsp(cc, pad);
        for (int i = n->nargs - 1; i >= 0; i--) {
            gen_expr(cc, n->args[i]);
            if (callee != NULL && i < callee->nparams &&
                callee->params[i] != NULL)
                emit_normalize_rax(cc, callee->params[i]->ty);
            emit_push_rax(cc);
        }
        static const uint8_t pop_lo[6] = {0x5F, 0x5E, 0x5A, 0x59, 0, 0}; // rdi rsi rdx rcx
        int nreg = n->nargs < 6 ? n->nargs : 6;
        for (int i = 0; i < nreg; i++) {
            if (i < 4) {
                emit8(cc, pop_lo[i]);
            } else if (i == 4) {
                emit8(cc, 0x41); emit8(cc, 0x58); // pop r8
            } else {
                emit8(cc, 0x41); emit8(cc, 0x59); // pop r9
            }
            cc->stack_depth -= 8;
        }
        emit8(cc, 0xE8);
        size_t off = cc->code_len;
        emit32(cc, 0);
        add_fixup(cc, 1, off, n->sym->fid);
        emit_add_rsp(cc, nstack * 8 + pad);
        emit_normalize_rax(cc, n->ty);
        return;
    }
    case ND_ICALL: {
        int extra = n->nargs > 6 ? n->nargs - 6 : 0;
        int pad = (((cc->stack_depth / 8) + 1 + extra) & 1) ? 8 : 0;
        if (pad)
            emit_sub_rsp(cc, pad);
        gen_expr(cc, n->lhs);
        emit_push_rax(cc); // callee address
        for (int i = n->nargs - 1; i >= 0; i--) {
            gen_expr(cc, n->args[i]);
            emit_push_rax(cc);
        }
        static const uint8_t pop_lo[6] = {0x5F, 0x5E, 0x5A, 0x59, 0, 0};
        int nreg = n->nargs < 6 ? n->nargs : 6;
        for (int i = 0; i < nreg; i++) {
            if (i < 4) {
                emit8(cc, pop_lo[i]);
            } else if (i == 4) {
                emit8(cc, 0x41); emit8(cc, 0x58);
            } else {
                emit8(cc, 0x41); emit8(cc, 0x59);
            }
            cc->stack_depth -= 8;
        }
        emit_load_rax_rsp_disp(cc, extra * 8); // callee address
        emit8(cc, 0xFF); emit8(cc, 0xD0); // call rax
        emit_add_rsp(cc, (extra + 1) * 8 + pad);
        emit_normalize_rax(cc, n->ty);
        return;
    }
    case ND_SYSCALL: {
        // __syscall(num, a1, a2, a3, a4, a5): Cardinal user ABI is
        // set=0 in r13, number in r12, args rdi rsi rdx r10 r8 r9.
        // Preserve callee-saved r12/r13 across the syscall.
        emit8(cc, 0x41); emit8(cc, 0x54); cc->stack_depth += 8; // push r12
        emit8(cc, 0x41); emit8(cc, 0x55); cc->stack_depth += 8; // push r13
        for (int i = n->nargs - 1; i >= 0; i--) {
            gen_expr(cc, n->args[i]);
            emit_push_rax(cc);
        }
        // Zero all argument registers first so omitted args are deterministic.
        emit8(cc, 0x31); emit8(cc, 0xFF);             // xor edi,edi
        emit8(cc, 0x31); emit8(cc, 0xF6);             // xor esi,esi
        emit8(cc, 0x31); emit8(cc, 0xD2);             // xor edx,edx
        emit8(cc, 0x45); emit8(cc, 0x31); emit8(cc, 0xD2); // xor r10d,r10d
        emit8(cc, 0x45); emit8(cc, 0x31); emit8(cc, 0xC0); // xor r8d,r8d
        emit8(cc, 0x45); emit8(cc, 0x31); emit8(cc, 0xC9); // xor r9d,r9d
        for (int i = 0; i < n->nargs; i++) {
            if (i == 0) { emit8(cc, 0x41); emit8(cc, 0x5C); }      // pop r12
            else if (i == 1) { emit8(cc, 0x5F); }                   // pop rdi
            else if (i == 2) { emit8(cc, 0x5E); }                   // pop rsi
            else if (i == 3) { emit8(cc, 0x5A); }                   // pop rdx
            else if (i == 4) { emit8(cc, 0x41); emit8(cc, 0x5A); }  // pop r10
            else if (i == 5) { emit8(cc, 0x41); emit8(cc, 0x58); }  // pop r8
            cc->stack_depth -= 8;
        }
        emit8(cc, 0x45); emit8(cc, 0x31); emit8(cc, 0xED); // xor r13d,r13d
        emit8(cc, 0x0F); emit8(cc, 0x05);                  // syscall
        emit8(cc, 0x41); emit8(cc, 0x5D); cc->stack_depth -= 8; // pop r13
        emit8(cc, 0x41); emit8(cc, 0x5C); cc->stack_depth -= 8; // pop r12
        return;
    }
    case ND_INTRIN: {
        if (n->op == INTRIN_ATOMIC_LOAD_N) {
            int order = node_mem_order(n->args[1]);
            type_t *bt = node_ptr_base_type(n->args[0]);
            gen_expr(cc, n->args[0]);
            emit_load_from_rax(cc, bt);
            emit_fence_load(cc, order);
            return;
        }
        if (n->op == INTRIN_ATOMIC_STORE_N) {
            int order = node_mem_order(n->args[2]);
            type_t *bt = node_ptr_base_type(n->args[0]);
            gen_expr(cc, n->args[0]);
            emit_push_rax(cc);
            gen_expr(cc, n->args[1]);
            emit8(cc, 0x48); emit8(cc, 0x89); emit8(cc, 0xC2); // mov rdx, rax (value)
            emit_pop_rcx(cc); // rcx = address
            emit8(cc, 0x48); emit8(cc, 0x89); emit8(cc, 0xD0); // mov rax, rdx
            emit_store_rax_to_rcx(cc, bt);
            emit_fence_store(cc, order);
            emit8(cc, 0x31); emit8(cc, 0xC0);
            return;
        }
        if (n->op == INTRIN_ATOMIC_EXCHANGE_N) {
            emit_atomic_rmw(cc, n, 5, 0);
            return;
        }
        if (n->op == INTRIN_ATOMIC_FETCH_ADD) {
            emit_atomic_rmw(cc, n, 0, 0);
            return;
        }
        if (n->op == INTRIN_ATOMIC_FETCH_SUB) {
            emit_atomic_rmw(cc, n, 1, 0);
            return;
        }
        if (n->op == INTRIN_ATOMIC_FETCH_AND) {
            emit_atomic_rmw(cc, n, 2, 0);
            return;
        }
        if (n->op == INTRIN_ATOMIC_FETCH_OR) {
            emit_atomic_rmw(cc, n, 3, 0);
            return;
        }
        if (n->op == INTRIN_ATOMIC_FETCH_XOR) {
            emit_atomic_rmw(cc, n, 4, 0);
            return;
        }
        if (n->op == INTRIN_ATOMIC_ADD_FETCH) {
            emit_atomic_rmw(cc, n, 0, 1);
            return;
        }
        if (n->op == INTRIN_ATOMIC_SUB_FETCH) {
            emit_atomic_rmw(cc, n, 1, 1);
            return;
        }
        if (n->op == INTRIN_ATOMIC_CMPXCHG_N) {
            emit_atomic_cmpxchg(cc, n);
            return;
        }
        if (n->op == INTRIN_SYNC_BOOL_CAS) {
            emit_sync_cas(cc, n, 1);
            return;
        }
        if (n->op == INTRIN_SYNC_VAL_CAS) {
            emit_sync_cas(cc, n, 0);
            return;
        }
        if (n->op == INTRIN_MMIO_READ8 || n->op == INTRIN_MMIO_READ16 ||
            n->op == INTRIN_MMIO_READ32 || n->op == INTRIN_MMIO_READ64 ||
            n->op == INTRIN_MMIO_WRITE8 || n->op == INTRIN_MMIO_WRITE16 ||
            n->op == INTRIN_MMIO_WRITE32 || n->op == INTRIN_MMIO_WRITE64) {
            int sz = 8;
            if (n->op == INTRIN_MMIO_READ8 || n->op == INTRIN_MMIO_WRITE8) sz = 1;
            else if (n->op == INTRIN_MMIO_READ16 || n->op == INTRIN_MMIO_WRITE16) sz = 2;
            else if (n->op == INTRIN_MMIO_READ32 || n->op == INTRIN_MMIO_WRITE32) sz = 4;
            type_t lt; lt = ty_ulong_s;
            lt.size = (size_t)sz;
            lt.is_unsigned = 1;
            type_t *mbt = node_ptr_base_type(n->args[0]);
            if (mbt != NULL)
                lt.addr_space = mbt->addr_space;
            for (int i = n->nargs - 1; i >= 0; i--) {
                gen_expr(cc, n->args[i]);
                emit_push_rax(cc);
            }
            emit8(cc, 0x5F); cc->stack_depth -= 8; // pop rdi = address
            if (n->op == INTRIN_MMIO_READ8 || n->op == INTRIN_MMIO_READ16 ||
                n->op == INTRIN_MMIO_READ32 || n->op == INTRIN_MMIO_READ64) {
                emit8(cc, 0x48); emit8(cc, 0x89); emit8(cc, 0xF8); // mov rax, rdi
                emit_load_from_rax(cc, &lt);
            } else {
                emit8(cc, 0x5E); cc->stack_depth -= 8; // pop rsi = value
                emit8(cc, 0x48); emit8(cc, 0x89); emit8(cc, 0xF0); // mov rax, rsi
                emit8(cc, 0x48); emit8(cc, 0x89); emit8(cc, 0xF9); // mov rcx, rdi
                emit_store_rax_to_rcx(cc, &lt);
                emit8(cc, 0x31); emit8(cc, 0xC0);
            }
            return;
        }
        for (int i = n->nargs - 1; i >= 0; i--) {
            gen_expr(cc, n->args[i]);
            emit_push_rax(cc);
        }
        if (n->nargs >= 1) {
            emit8(cc, 0x5F); // pop rdi
            cc->stack_depth -= 8;
        }
        if (n->nargs >= 2) {
            emit8(cc, 0x5E); // pop rsi
            cc->stack_depth -= 8;
        }
        switch (n->op) {
        case INTRIN_OUTB:
        case INTRIN_OUTW:
        case INTRIN_OUTL:
            emit8(cc, 0x48); emit8(cc, 0x89); emit8(cc, 0xFA); // mov rdx, rdi
            emit8(cc, 0x48); emit8(cc, 0x89); emit8(cc, 0xF0); // mov rax, rsi
            if (n->op == INTRIN_OUTB) emit8(cc, 0xEE);
            else if (n->op == INTRIN_OUTW) { emit8(cc, 0x66); emit8(cc, 0xEF); }
            else emit8(cc, 0xEF);
            break;
        case INTRIN_INB:
            emit8(cc, 0x48); emit8(cc, 0x89); emit8(cc, 0xFA); // mov rdx, rdi
            emit8(cc, 0xEC); // in al, dx
            emit8(cc, 0x48); emit8(cc, 0x0F); emit8(cc, 0xB6); emit8(cc, 0xC0);
            break;
        case INTRIN_INW:
            emit8(cc, 0x48); emit8(cc, 0x89); emit8(cc, 0xFA);
            emit8(cc, 0x66); emit8(cc, 0xED); // in ax, dx
            emit8(cc, 0x48); emit8(cc, 0x0F); emit8(cc, 0xB7); emit8(cc, 0xC0);
            break;
        case INTRIN_INL:
            emit8(cc, 0x48); emit8(cc, 0x89); emit8(cc, 0xFA);
            emit8(cc, 0xED); // in eax, dx
            emit8(cc, 0x89); emit8(cc, 0xC0); // mov eax, eax (zero extend)
            break;
        case INTRIN_WRMSR:
            emit8(cc, 0x89); emit8(cc, 0xF9); // mov ecx, edi
            emit8(cc, 0x48); emit8(cc, 0x89); emit8(cc, 0xF0); // mov rax, rsi
            emit8(cc, 0x48); emit8(cc, 0x89); emit8(cc, 0xF2); // mov rdx, rsi
            emit8(cc, 0x48); emit8(cc, 0xC1); emit8(cc, 0xEA); emit8(cc, 0x20); // shr rdx,32
            emit8(cc, 0x0F); emit8(cc, 0x30); // wrmsr
            emit8(cc, 0x31); emit8(cc, 0xC0);
            break;
        case INTRIN_RDMSR:
            emit8(cc, 0x89); emit8(cc, 0xF9); // mov ecx, edi
            emit8(cc, 0x0F); emit8(cc, 0x32); // rdmsr
            emit8(cc, 0x48); emit8(cc, 0xC1); emit8(cc, 0xE2); emit8(cc, 0x20); // shl rdx,32
            emit8(cc, 0x48); emit8(cc, 0x09); emit8(cc, 0xD0); // or rax,rdx
            break;
        case INTRIN_HALT:
            emit8(cc, 0xF4);
            break;
        case INTRIN_CLI:
            emit8(cc, 0x9C); cc->stack_depth += 8; // pushfq
            emit8(cc, 0x58); cc->stack_depth -= 8; // pop rax
            emit8(cc, 0xFA); // cli
            emit8(cc, 0x48); emit8(cc, 0x25);
            emit32(cc, 0x200); // and rax, 0x200
            break;
        case INTRIN_STI: {
            int skip = new_label(cc);
            emit8(cc, 0x48); emit8(cc, 0x85); emit8(cc, 0xFF); // test rdi,rdi
            emit_jcc_label(cc, 0x84, skip);
            emit8(cc, 0xFB); // sti
            bind_label(cc, skip);
            break;
        }
        case INTRIN_PAUSE:
            emit8(cc, 0xF3); emit8(cc, 0x90);
            break;
        case INTRIN_POPCNT64:
            emit8(cc, 0xF3); emit8(cc, 0x48); emit8(cc, 0x0F); emit8(cc, 0xB8); emit8(cc, 0xC7);
            break;
        case INTRIN_POPCNT32:
            emit8(cc, 0xF3); emit8(cc, 0x0F); emit8(cc, 0xB8); emit8(cc, 0xC7);
            break;
        case INTRIN_SYNC_LOCK_TEST_AND_SET: {
            int sz = node_ptr_size(n->args[0]);
            type_t *bt = node_ptr_base_type(n->args[0]);
            int gs = (bt != NULL && bt->addr_space == 256) ? 1 : 0;
            emit8(cc, 0x48); emit8(cc, 0x89); emit8(cc, 0xF0); // mov rax, rsi
            if (gs) emit8(cc, 0x65);
            if (sz == 1) {
                emit8(cc, 0x86); emit8(cc, 0x07); // xchg al, [rdi]
            } else if (sz == 2) {
                emit8(cc, 0x66); emit8(cc, 0x87); emit8(cc, 0x07); // xchg ax, [rdi]
            } else if (sz == 4) {
                emit8(cc, 0x87); emit8(cc, 0x07); // xchg eax, [rdi]
            } else {
                emit8(cc, 0x48); emit8(cc, 0x87); emit8(cc, 0x07); // xchg rax, [rdi]
            }
            emit_normalize_rax(cc, bt);
            break;
        }
        case INTRIN_SYNC_LOCK_RELEASE: {
            type_t *bt = node_ptr_base_type(n->args[0]);
            emit8(cc, 0x31); emit8(cc, 0xC0); // xor eax, eax
            emit8(cc, 0x48); emit8(cc, 0x89); emit8(cc, 0xF9); // mov rcx, rdi
            emit_store_rax_to_rcx(cc, bt);
            break;
        }
        case INTRIN_SYNC_SYNCHRONIZE:
            emit8(cc, 0x0F); emit8(cc, 0xAE); emit8(cc, 0xF0); // mfence
            break;
        case INTRIN_ATOMIC_THREAD_FENCE:
            if (n->nargs >= 1)
                emit_thread_fence(cc, node_mem_order(n->args[0]));
            else
                emit_mfence(cc);
            break;
        case INTRIN_ATOMIC_SIGNAL_FENCE:
        case INTRIN_BARRIER:
            break;
        case INTRIN_ADDRSPACE_RAW:
            emit8(cc, 0x48); emit8(cc, 0x89); emit8(cc, 0xF8); // mov rax, rdi
            break;
        default:
            break;
        }
        return;
    }
    default:
        cc_error(cc, n->line, "unsupported expression");
        return;
    }
}

static int get_fn_label(cc_t *cc, const char *name, int line)
{
    for (int i = 0; i < cc->fn_label_count; i++) {
        if (strcmp(cc->fn_labels[i].name, name) == 0)
            return cc->fn_labels[i].id;
    }
    if (cc->fn_label_count >= 64) {
        cc_error(cc, line, "too many labels in function");
        return -1;
    }
    int id = new_label(cc);
    cc->fn_labels[cc->fn_label_count].name = arena_strndup(cc, name, (int)strlen(name));
    cc->fn_labels[cc->fn_label_count].id = id;
    cc->fn_label_count++;
    return id;
}

static void collect_cases(node_t *n, node_t **arr, int *count, int max)
{
    if (n == NULL || n->kind == ND_SWITCH)
        return;
    if (n->kind == ND_CASE) {
        if (*count < max)
            arr[(*count)++] = n;
        collect_cases(n->lhs, arr, count, max);
        return;
    }
    if (n->kind == ND_BLOCK) {
        for (node_t *s = n->body; s != NULL; s = s->next)
            collect_cases(s, arr, count, max);
        return;
    }
    if (n->kind == ND_IF) {
        collect_cases(n->then_b, arr, count, max);
        collect_cases(n->else_b, arr, count, max);
        return;
    }
    if (n->kind == ND_WHILE || n->kind == ND_FOR)
        collect_cases(n->body, arr, count, max);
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
    case ND_SWITCH: {
        node_t *cases[64];
        int ncases = 0;
        collect_cases(n->body, cases, &ncases, 64);
        int lend = new_label(cc);
        int ldef = -1;
        for (int i = 0; i < ncases; i++) {
            cases[i]->op = new_label(cc);
            if (cases[i]->str_id == 1)
                ldef = cases[i]->op;
        }
        gen_expr(cc, n->cond);
        for (int i = 0; i < ncases; i++) {
            if (cases[i]->str_id == 1)
                continue;
            emit_movabs_rcx_imm(cc, (uint64_t)cases[i]->ival);
            emit8(cc, 0x48); emit8(cc, 0x39); emit8(cc, 0xC8); // cmp rax, rcx
            emit_jcc_label(cc, 0x84, cases[i]->op);            // je case
        }
        if (ldef >= 0)
            emit_jmp_label(cc, ldef);
        else
            emit_jmp_label(cc, lend);
        bool pushed = false;
        if (cc->break_sp < 64) {
            cc->break_labels[cc->break_sp++] = lend;
            pushed = true;
        }
        gen_stmt(cc, n->body);
        if (pushed)
            cc->break_sp--;
        bind_label(cc, lend);
        return;
    }
    case ND_CASE:
        bind_label(cc, n->op);
        gen_stmt(cc, n->lhs);
        return;
    case ND_LABEL: {
        int id = get_fn_label(cc, n->label_name, n->line);
        if (id < 0) return;
        bind_label(cc, id);
        gen_stmt(cc, n->lhs);
        return;
    }
    case ND_GOTO: {
        int id = get_fn_label(cc, n->label_name, n->line);
        if (id < 0) return;
        emit_jmp_label(cc, id);
        return;
    }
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
    case ND_DO_WHILE: {
        int lbegin = new_label(cc);
        int lcont = new_label(cc);
        int lend = new_label(cc);
        bind_label(cc, lbegin);
        bool pushed = false;
        if (cc->break_sp < 64 && cc->cont_sp < 64) {
            cc->break_labels[cc->break_sp++] = lend;
            cc->cont_labels[cc->cont_sp++] = lcont;
            pushed = true;
        }
        gen_stmt(cc, n->body);
        if (pushed) { cc->break_sp--; cc->cont_sp--; }
        bind_label(cc, lcont);
        gen_expr(cc, n->cond);
        emit8(cc, 0x48); emit8(cc, 0x85); emit8(cc, 0xC0);
        emit_jcc_label(cc, 0x85, lbegin); // jnz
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
        if (n->lhs != NULL) {
            gen_expr(cc, n->lhs);
            if (cc->cur_func >= 0 && cc->cur_func < cc->nfuncs) {
                type_t *rt = cc->funcs[cc->cur_func].sym->ty;
                emit_normalize_rax(cc, rt);
            }
        }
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
    if (sym->ty->size == 0)
        return;
    if (sym->ty->kind == TY_STRUCT && n->lhs != NULL) {
        // Struct copy initializer (e.g. attr_info_t a = b;) must copy before
        // the aggregate zero-initialization path below.
        if (sym->is_local)
            emit_lea_rax_rbp(cc, -sym->offset);
        else
            emit_movabs_rax_fixup(cc, 2, sym->gid);
        emit_push_rax(cc);
        gen_addr(cc, n->lhs);
        emit_pop_rcx(cc);
        emit_copy_struct(cc, sym->ty->size,
                         n->lhs->ty && n->lhs->ty->addr_space == 256,
                         sym->ty->addr_space == 256);
        return;
    }
    if (sym->ty->kind == TY_ARRAY || sym->ty->kind == TY_STRUCT) {
        // Zero the object byte-by-byte (small objects; keeps code tiny).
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
        return;
    }
    if (sym->is_local)
        emit_lea_rax_rbp(cc, -sym->offset);
    else
        emit_movabs_rax_fixup(cc, 2, sym->gid);
    emit_push_rax(cc);
    if (n->lhs != NULL) {
        gen_expr(cc, n->lhs);
        if (sym->ty->is_bool)
            emit_bool_normalize(cc);
    } else {
        emit8(cc, 0x31); emit8(cc, 0xC0); // xor eax,eax
    }
    emit_pop_rcx(cc);
    emit_store_rax_to_rcx(cc, sym->ty);
}

static int node_has_call(node_t *n)
{
    if (n == NULL)
        return 0;
    if (n->kind == ND_CALL || n->kind == ND_ICALL || n->kind == ND_SYSCALL)
        return 1;
    if (node_has_call(n->lhs) || node_has_call(n->rhs) ||
        node_has_call(n->cond) || node_has_call(n->then_b) ||
        node_has_call(n->else_b) || node_has_call(n->init) ||
        node_has_call(n->inc) || node_has_call(n->body) ||
        node_has_call(n->next))
        return 1;
    for (int i = 0; i < n->nargs; i++) {
        if (node_has_call(n->args[i]))
            return 1;
    }
    return 0;
}

static void gen_function(cc_t *cc, int fid)
{
    func_t *fn = &cc->funcs[fid];
    if (!fn->defined || fn->body == NULL)
        return;
    bool naked = fn->sym->naked != 0;
    bool interrupt = fn->sym->interrupt != 0;
    if (interrupt && fn->nparams > 0) {
        cc_error(cc, 0, "interrupt handler cannot take parameters");
        return;
    }
    if (naked && (fn->nparams > 0 || fn->frame_size > 8)) {
        cc_error(cc, 0, "naked function cannot have parameters or locals");
        return;
    }
    if (naked && node_has_call(fn->body)) {
        cc_error(cc, 0, "naked function cannot call other functions");
        return;
    }
    fn->code_off = (int)cc->code_len;
    cc->cur_func = fid;

    bool use_canary = !naked && fn->frame_size > 8;
    uint64_t canary = 0x595e9fbd94fda766ULL ^ cc->text_base ^
                      (uint64_t)fn->code_off;
    size_t frame = use_canary ? align_up((size_t)fn->frame_size, 16) : 0;
    if (!naked) {
        if (interrupt) {
            // Save all general-purpose registers; the CPU interrupt frame sits
            // above them and iretq restores control at the epilogue.
            static const uint8_t push_lo[7] = {0x50, 0x51, 0x52, 0x53, 0x55, 0x56, 0x57};
            for (int i = 0; i < 7; i++) emit8(cc, push_lo[i]);
            for (int r = 8; r <= 15; r++) {
                emit8(cc, 0x41);
                emit8(cc, (uint8_t)(0x50 + (r - 8)));
            }
            emit8(cc, 0x48); emit8(cc, 0x89); emit8(cc, 0xE5); // mov rbp, rsp
            emit8(cc, 0x48); emit8(cc, 0x83); emit8(cc, 0xE4); emit8(cc, 0xF0); // and rsp, -16
            if (frame > 0) {
                emit8(cc, 0x48); emit8(cc, 0x81); emit8(cc, 0xEC);
                emit32(cc, (uint32_t)frame);
            }
            if (use_canary) {
                emit_movabs_rax_imm(cc, canary);
                emit_store_reg_rbp(cc, 0, -8);
            }
        } else {
            emit8(cc, 0x55); // push rbp
            emit8(cc, 0x48); emit8(cc, 0x89); emit8(cc, 0xE5); // mov rbp, rsp
            if (frame > 0) {
                emit8(cc, 0x48); emit8(cc, 0x81); emit8(cc, 0xEC);
                emit32(cc, (uint32_t)frame);
            }
            if (use_canary) {
                emit_movabs_rax_imm(cc, canary);
                emit_store_reg_rbp(cc, 0, -8);
            }
            static const int arg_regs[6] = {7, 6, 2, 1, 8, 9}; // rdi rsi rdx rcx r8 r9
            for (int i = 0; i < fn->nparams && i < 6; i++)
                emit_store_reg_rbp(cc, arg_regs[i], -fn->params[i]->offset);
            for (int i = 6; i < fn->nparams; i++) {
                emit_load_rax_rbp(cc, 16 + (i - 6) * 8);
                emit_store_reg_rbp(cc, 0, -fn->params[i]->offset);
            }
        }
    }

    cc->stack_depth = 0;
    int ep = new_label(cc);
    cc->epilogue_label = ep;
    int saved_break = cc->break_sp;
    int saved_cont = cc->cont_sp;
    cc->break_sp = 0;
    cc->cont_sp = 0;
    cc->fn_label_count = 0;

    gen_stmt(cc, fn->body);

    cc->break_sp = saved_break;
    cc->cont_sp = saved_cont;

    for (int i = 0; i < cc->fn_label_count; i++) {
        int id = cc->fn_labels[i].id;
        if (id < 0 || id >= cc->nlabels || cc->label_pos[id] < 0) {
            cc_error(cc, 0, "goto to undefined label");
            return;
        }
    }

    emit8(cc, 0x31); emit8(cc, 0xC0); // xor eax,eax
    bind_label(cc, ep);
    if (use_canary) {
        // Preserve rax (return value); check rbp-8 against the per-function
        // canary and trap with ud2 on mismatch.
        emit8(cc, 0x48); emit8(cc, 0x8B); emit8(cc, 0x95);
        emit32(cc, (uint32_t)-8); // mov rdx, [rbp-8]
        emit_movabs_rcx_imm(cc, canary);
        emit8(cc, 0x48); emit8(cc, 0x39); emit8(cc, 0xCA); // cmp rdx, rcx
        int canary_ok = new_label(cc);
        emit_jcc_label(cc, 0x84, canary_ok);
        emit8(cc, 0x0F); emit8(cc, 0x0B); // ud2
        bind_label(cc, canary_ok);
    }
    if (naked) {
        emit8(cc, 0xC3); // ret
        return;
    }
    if (interrupt) {
        emit8(cc, 0x48); emit8(cc, 0x89); emit8(cc, 0xEC); // mov rsp, rbp
        for (int r = 15; r >= 8; r--) {
            emit8(cc, 0x41);
            emit8(cc, (uint8_t)(0x58 + (r - 8)));
        }
        static const uint8_t pop_lo[7] = {0x5F, 0x5E, 0x5D, 0x5B, 0x5A, 0x59, 0x58};
        for (int i = 0; i < 7; i++) emit8(cc, pop_lo[i]);
        emit8(cc, 0x48); emit8(cc, 0xCF); // iretq
        return;
    }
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

typedef struct elf_sec {
    char name[64];
    int sh_name;
    int kind; // 1 code, 2 data, 3 bss
    size_t off;
    size_t len;
    size_t align;
} elf_sec_t;

static size_t global_align(symbol_t *g)
{
    size_t al = g->ty->align;
    if (al < 1) al = 1;
    if (g->aligned > 0 && (size_t)g->aligned > al)
        al = (size_t)g->aligned;
    return al;
}

static void elf_sec_set_name(char *dst, const char *src)
{
    int i = 0;
    while (src[i] != 0 && i < 63) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = 0;
}

static int elf_sec_find(elf_sec_t *arr, int count, const char *name)
{
    for (int i = 0; i < count; i++)
        if (strcmp(arr[i].name, name) == 0)
            return i;
    return -1;
}

static int elf_sec_add(elf_sec_t *arr, int *count, int max, const char *name,
                       int kind)
{
    int idx = elf_sec_find(arr, *count, name);
    if (idx >= 0)
        return idx;
    if (*count >= max)
        return -1;
    elf_sec_t *sec = &arr[*count];
    memset(sec, 0, sizeof(*sec));
    elf_sec_set_name(sec->name, name);
    sec->kind = kind;
    sec->sh_name = 0;
    sec->off = 0;
    sec->len = 0;
    sec->align = 0;
    (*count)++;
    return *count - 1;
}

static int shstr_append(char *buf, size_t cap, size_t *len, const char *name)
{
    size_t off = *len;
    size_t n = strlen(name);
    if (*len + n + 1 > cap)
        return -1;
    for (size_t i = 0; i < n; i++)
        buf[*len + i] = name[i];
    buf[*len + n] = 0;
    *len += n + 1;
    return (int)off;
}

static int emit_elf(cc_t *cc, uint64_t text_base, tinycc_result_t *out)
{
    // Locate main / explicit entry attribute and emit the _start stub if needed.
    int main_fid = -1;
    int entry_fid = -1;
    for (int i = 0; i < cc->nfuncs; i++) {
        if (!cc->funcs[i].defined)
            continue;
        if (strcmp(cc->funcs[i].sym->name, "main") == 0)
            main_fid = i;
        if (cc->funcs[i].sym->is_entry)
            entry_fid = i;
    }

    uint64_t entry = 0;
    int first_fid = -1;
    for (int i = 0; i < cc->nfuncs; i++) {
        if (cc->funcs[i].defined && first_fid < 0)
            first_fid = i;
    }
    if (first_fid < 0) {
        cc_error(cc, 0, "no functions to compile");
        return -1;
    }

    // Group functions by requested section (default .text). .text is always
    // emitted first and holds the _start stub when main is present.
    elf_sec_t fsecs[16];
    int nfsecs = 0;
    if (elf_sec_add(fsecs, &nfsecs, 16, ".text", 1) < 0) {
        cc_error(cc, 0, "too many function sections");
        return -1;
    }
    for (int i = 0; i < cc->nfuncs; i++) {
        if (!cc->funcs[i].defined)
            continue;
        const char *sec = cc->funcs[i].sym->section[0] != 0
                              ? cc->funcs[i].sym->section : ".text";
        if (elf_sec_add(fsecs, &nfsecs, 16, sec, 1) < 0) {
            cc_error(cc, 0, "too many function sections");
            return -1;
        }
    }
    for (int s = 0; s < nfsecs; s++) {
        size_t falign = 16;
        for (int i = 0; i < cc->nfuncs; i++) {
            if (!cc->funcs[i].defined)
                continue;
            const char *sec = cc->funcs[i].sym->section[0] != 0
                                  ? cc->funcs[i].sym->section : ".text";
            if (strcmp(sec, fsecs[s].name) != 0)
                continue;
            if (cc->funcs[i].sym->aligned > 0 &&
                (size_t)cc->funcs[i].sym->aligned > falign)
                falign = (size_t)cc->funcs[i].sym->aligned;
        }
        while ((text_base + cc->code_len) % falign != 0)
            emit8(cc, 0x90); // NOP padding for section/function alignment
        fsecs[s].align = falign;
        fsecs[s].off = cc->code_len;
        for (int i = 0; i < cc->nfuncs; i++) {
            if (!cc->funcs[i].defined)
                continue;
            const char *sec = cc->funcs[i].sym->section[0] != 0
                                  ? cc->funcs[i].sym->section : ".text";
            if (strcmp(sec, fsecs[s].name) != 0)
                continue;
            if (cc->funcs[i].sym->aligned > 1) {
                size_t fa = (size_t)cc->funcs[i].sym->aligned;
                while ((text_base + cc->code_len) % fa != 0)
                    emit8(cc, 0x90);
            }
            gen_function(cc, i);
            if (cc->err)
                return -1;
        }
        if (strcmp(fsecs[s].name, ".text") == 0 &&
            entry_fid < 0 && main_fid >= 0) {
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
        }
        fsecs[s].len = cc->code_len - fsecs[s].off;
    }

    if (entry_fid >= 0) {
        entry = text_base + (uint64_t)cc->funcs[entry_fid].code_off;
    } else if (main_fid < 0) {
        entry = text_base + (uint64_t)cc->funcs[first_fid].code_off;
    }

    size_t text_len = cc->code_len;
    uint64_t data_base = 0;

    // Group globals by requested section. Default zero-initialized objects go
    // to .bss (NOBITS) so large kernel arrays do not bloat the image. A custom
    // section that contains any initialized object becomes PROGBITS (data).
    elf_sec_t dsecs[16];
    elf_sec_t bsecs[16];
    int ndsecs = 0, nbsecs = 0;
    if (elf_sec_add(dsecs, &ndsecs, 16, ".data", 2) < 0 ||
        elf_sec_add(bsecs, &nbsecs, 16, ".bss", 3) < 0) {
        cc_error(cc, 0, "too many data sections");
        return -1;
    }
    char cnames[16][64];
    int chas[16];
    int ncustom = 0;
    memset(cnames, 0, sizeof(cnames));
    memset(chas, 0, sizeof(chas));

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
        size_t al = global_align(g);
        if (g->is_percore) {
            int has_pinit = (g->init_kind != 0 || g->ginit != NULL);
            if (has_pinit &&
                !(g->init_kind == 1 && g->init_val == 0 && g->ginit == NULL)) {
                cc_error(cc, 0, "per-core global initializer must be zero");
                return -1;
            }
            if (g->section[0] == 0)
                elf_sec_set_name(g->section, ".percore");
            cc->percore_cursor = align_up(cc->percore_cursor, al);
            g->data_off = (int)cc->percore_cursor;
            g->in_bss = 2;
            cc->percore_cursor += g->ty->size;
            continue;
        }
        int has_init = !(g->init_kind == 0 && g->ginit == NULL);
        if (g->section[0] == 0) {
            if (has_init)
                elf_sec_set_name(g->section, ".data");
            else
                elf_sec_set_name(g->section, ".bss");
        }
        if (strcmp(g->section, ".data") == 0) {
            g->in_bss = 0;
        } else if (strcmp(g->section, ".bss") == 0) {
            if (has_init) {
                cc_error(cc, 0, "initialized object cannot be placed in .bss");
                return -1;
            }
            g->in_bss = 1;
        } else {
            int idx = -1;
            for (int k = 0; k < ncustom; k++) {
                if (strcmp(cnames[k], g->section) == 0) { idx = k; break; }
            }
            if (idx < 0) {
                if (ncustom >= 16) {
                    cc_error(cc, 0, "too many custom data sections");
                    return -1;
                }
                idx = ncustom++;
                elf_sec_set_name(cnames[idx], g->section);
                chas[idx] = 0;
            }
            if (has_init)
                chas[idx] = 1;
        }
    }

    for (int i = 0; i < cc->nglobals; i++) {
        symbol_t *g = cc->globals[i];
        if (g->is_percore)
            continue;
        if (strcmp(g->section, ".data") == 0 ||
            strcmp(g->section, ".bss") == 0)
            continue;
        int idx = -1;
        for (int k = 0; k < ncustom; k++) {
            if (strcmp(cnames[k], g->section) == 0) { idx = k; break; }
        }
        int is_data = (idx >= 0 && chas[idx]) ? 1 : 0;
        g->in_bss = is_data ? 0 : 1;
        if (is_data) {
            if (elf_sec_add(dsecs, &ndsecs, 16, g->section, 2) < 0) {
                cc_error(cc, 0, "too many data sections");
                return -1;
            }
        } else {
            if (elf_sec_add(bsecs, &nbsecs, 16, g->section, 3) < 0) {
                cc_error(cc, 0, "too many data sections");
                return -1;
            }
        }
    }

    size_t data_cursor = 0;
    size_t bss_cursor = 0;
    size_t max_dalign = 16;
    size_t max_balign = 16;
    // Default .data section, followed by string literals, then custom data.
    dsecs[0].align = 16;
    for (int i = 0; i < cc->nglobals; i++) {
        symbol_t *g = cc->globals[i];
        if (g->is_percore || g->in_bss != 0)
            continue;
        if (strcmp(g->section, dsecs[0].name) != 0)
            continue;
        size_t al = global_align(g);
        if (al > dsecs[0].align) dsecs[0].align = al;
    }
    if (dsecs[0].align > max_dalign) max_dalign = dsecs[0].align;
    data_cursor = align_up(data_cursor, dsecs[0].align);
    dsecs[0].off = data_cursor;
    for (int i = 0; i < cc->nglobals; i++) {
        symbol_t *g = cc->globals[i];
        if (g->is_percore || g->in_bss != 0)
            continue;
        if (strcmp(g->section, dsecs[0].name) != 0)
            continue;
        data_cursor = align_up(data_cursor, global_align(g));
        g->data_off = (int)data_cursor;
        data_cursor += g->ty->size;
    }
    for (int i = 0; i < cc->nstrings; i++) {
        cc->strings[i].off = (int)data_cursor;
        data_cursor += (size_t)cc->strings[i].len + 1;
    }
    dsecs[0].len = data_cursor - dsecs[0].off;
    for (int s = 1; s < ndsecs; s++) {
        size_t salign = 1;
        for (int i = 0; i < cc->nglobals; i++) {
            symbol_t *g = cc->globals[i];
            if (g->is_percore || g->in_bss != 0)
                continue;
            if (strcmp(g->section, dsecs[s].name) != 0)
                continue;
            size_t al = global_align(g);
            if (al > salign) salign = al;
        }
        dsecs[s].align = salign;
        if (salign > max_dalign) max_dalign = salign;
        data_cursor = align_up(data_cursor, salign);
        dsecs[s].off = data_cursor;
        for (int i = 0; i < cc->nglobals; i++) {
            symbol_t *g = cc->globals[i];
            if (g->is_percore || g->in_bss != 0)
                continue;
            if (strcmp(g->section, dsecs[s].name) != 0)
                continue;
            data_cursor = align_up(data_cursor, global_align(g));
            g->data_off = (int)data_cursor;
            data_cursor += g->ty->size;
        }
        dsecs[s].len = data_cursor - dsecs[s].off;
    }
    // Default .bss section, then custom bss sections.
    bsecs[0].align = 16;
    for (int i = 0; i < cc->nglobals; i++) {
        symbol_t *g = cc->globals[i];
        if (g->is_percore || g->in_bss != 1)
            continue;
        if (strcmp(g->section, bsecs[0].name) != 0)
            continue;
        size_t al = global_align(g);
        if (al > bsecs[0].align) bsecs[0].align = al;
    }
    if (bsecs[0].align > max_balign) max_balign = bsecs[0].align;
    bss_cursor = align_up(bss_cursor, bsecs[0].align);
    bsecs[0].off = bss_cursor;
    for (int i = 0; i < cc->nglobals; i++) {
        symbol_t *g = cc->globals[i];
        if (g->is_percore || g->in_bss != 1)
            continue;
        if (strcmp(g->section, bsecs[0].name) != 0)
            continue;
        bss_cursor = align_up(bss_cursor, global_align(g));
        g->data_off = (int)bss_cursor;
        bss_cursor += g->ty->size;
    }
    bsecs[0].len = bss_cursor - bsecs[0].off;
    for (int s = 1; s < nbsecs; s++) {
        size_t salign = 1;
        for (int i = 0; i < cc->nglobals; i++) {
            symbol_t *g = cc->globals[i];
            if (g->is_percore || g->in_bss != 1)
                continue;
            if (strcmp(g->section, bsecs[s].name) != 0)
                continue;
            size_t al = global_align(g);
            if (al > salign) salign = al;
        }
        bsecs[s].align = salign;
        if (salign > max_balign) max_balign = salign;
        bss_cursor = align_up(bss_cursor, salign);
        bsecs[s].off = bss_cursor;
        for (int i = 0; i < cc->nglobals; i++) {
            symbol_t *g = cc->globals[i];
            if (g->is_percore || g->in_bss != 1)
                continue;
            if (strcmp(g->section, bsecs[s].name) != 0)
                continue;
            bss_cursor = align_up(bss_cursor, global_align(g));
            g->data_off = (int)bss_cursor;
            bss_cursor += g->ty->size;
        }
        bsecs[s].len = bss_cursor - bsecs[s].off;
    }
    size_t data_len = data_cursor;
    size_t bss_len = bss_cursor;
    size_t data_base_align = max_dalign > 4096 ? max_dalign : 4096;
    size_t bss_base_align = max_balign > 4096 ? max_balign : 4096;
    data_base = align_up(text_base + text_len, data_base_align);
    uint64_t bss_base = align_up(data_base + data_len, bss_base_align);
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
        if (g->in_bss)
            continue;
        uint8_t *dst = data + g->data_off;
        if (g->init_kind == 1) {
            if (g->ty->kind == TY_ARRAY) {
                cc_error(cc, 0, "array global needs a string initializer");
                free(data);
                return -1;
            }
            size_t sz = g->ty->size;
            if (sz != 1 && sz != 2 && sz != 4 && sz != 8) {
                cc_error(cc, 0, "unsupported global initializer size");
                free(data);
                return -1;
            }
            write_le(dst, (uint64_t)g->init_val, (int)sz);
        } else if (g->init_kind == 2) {
            add_dfix(cc, g->data_off, 3, g->init_str);
        } else if (g->init_kind == 3) {
            strlit_t *sl = &cc->strings[g->init_str];
            for (int j = 0; j <= sl->len && (size_t)j < g->ty->size; j++)
                dst[j] = (uint8_t)sl->data[j];
        }
        for (ginit_t *e = g->ginit; e != NULL; e = e->next) {
            if (e->off < 0 || e->off + e->size > (int)g->ty->size) {
                cc_error(cc, 0, "global initializer out of bounds");
                free(data);
                return -1;
            }
            uint8_t *d = dst + e->off;
            if (e->kind == 1) {
                write_le(d, (uint64_t)e->val, e->size);
            } else if (e->kind == 2) {
                add_dfix(cc, g->data_off + e->off, 3, e->str_id);
            } else if (e->kind == 3) {
                strlit_t *sl = &cc->strings[e->str_id];
                int n = sl->len + 1;
                if (n > e->size) n = e->size;
                for (int j = 0; j < n; j++)
                    d[j] = (uint8_t)sl->data[j];
            } else if (e->kind == 4) {
                add_dfix(cc, g->data_off + e->off, 4, (int)e->val);
            } else if (e->kind == 5) {
                size_t ub = (size_t)e->size;
                uint64_t unit_mask = ub >= 8 ? ~(uint64_t)0 : (((uint64_t)1 << (ub * 8)) - 1);
                uint64_t mask = e->bit_width >= 64 ? ~(uint64_t)0 : (((uint64_t)1 << e->bit_width) - 1);
                uint64_t old = 0;
                for (size_t i = 0; i < ub; i++)
                    old |= (uint64_t)d[i] << (8 * i);
                uint64_t field = ((uint64_t)e->val & mask) << e->bit_offset;
                old = (old & (~(mask << e->bit_offset) & unit_mask)) | field;
                for (size_t i = 0; i < ub; i++)
                    d[i] = (uint8_t)(old >> (8 * i));
            }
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
            symbol_t *fg = cc->globals[f->id];
            uint64_t addr = (fg->in_bss ? bss_base : data_base) + (uint64_t)fg->data_off;
            write_le(p, addr, 8);
        } else if (f->kind == 3) {
            if (f->id < 0 || f->id >= cc->nstrings) {
                cc_error(cc, 0, "bad string reference");
                free(data);
                return -1;
            }
            uint64_t addr = data_base + (uint64_t)cc->strings[f->id].off;
            write_le(p, addr, 8);
        } else if (f->kind == 4) {
            if (f->id < 0 || f->id >= cc->nfuncs || cc->funcs[f->id].code_off < 0) {
                cc_error(cc, 0, "reference to undefined function");
                free(data);
                return -1;
            }
            uint64_t addr = text_base + (uint64_t)cc->funcs[f->id].code_off;
            write_le(p, addr, 8);
        } else if (f->kind == 5) {
            if (f->id < 0 || f->id >= cc->nglobals) {
                cc_error(cc, 0, "bad per-core reference");
                free(data);
                return -1;
            }
            write_le(p, (uint64_t)cc->globals[f->id]->data_off, 8);
        }
    }
    for (int i = 0; i < cc->ndfixes; i++) {
        dfix_t *f = &cc->dfixes[i];
        uint64_t addr = 0;
        if (f->kind == 4) {
            if (f->id < 0 || f->id >= cc->nfuncs || cc->funcs[f->id].code_off < 0) {
                cc_error(cc, 0, "reference to undefined function");
                free(data);
                return -1;
            }
            addr = text_base + (uint64_t)cc->funcs[f->id].code_off;
        } else {
            addr = data_base + (uint64_t)cc->strings[f->id].off;
        }
        write_le(data + f->off, addr, 8);
    }

    // Build ELF file with custom section headers.
    elf_sec_t extra[48];
    int nextra = 0;
    for (int i = 1; i < nfsecs; i++) {
        extra[nextra] = fsecs[i];
        extra[nextra].kind = 1;
        nextra++;
    }
    for (int i = 1; i < ndsecs; i++) {
        extra[nextra] = dsecs[i];
        extra[nextra].kind = 2;
        nextra++;
    }
    for (int i = 1; i < nbsecs; i++) {
        extra[nextra] = bsecs[i];
        extra[nextra].kind = 3;
        nextra++;
    }

    for (int i = 0; i < nextra; i++) {
        if (strcmp(extra[i].name, ".text") == 0 ||
            strcmp(extra[i].name, ".data") == 0 ||
            strcmp(extra[i].name, ".bss") == 0) {
            cc_error(cc, 0, "custom section name collides with a standard section");
            free(data);
            return -1;
        }
        for (int j = 0; j < i; j++) {
            if (strcmp(extra[i].name, extra[j].name) == 0) {
                cc_error(cc, 0, "duplicate custom section name");
                free(data);
                return -1;
            }
        }
    }

    char *shstr = (char *)arena_alloc(cc, 4096);
    if (shstr == NULL) {
        cc_error(cc, 0, "out of memory");
        free(data);
        return -1;
    }
    size_t shstr_len = 1;
    shstr[0] = 0;
    int sh_name_text = shstr_append(shstr, 4096, &shstr_len, ".text");
    int sh_name_data = shstr_append(shstr, 4096, &shstr_len, ".data");
    int sh_name_bss = shstr_append(shstr, 4096, &shstr_len, ".bss");
    if (sh_name_text < 0 || sh_name_data < 0 || sh_name_bss < 0) {
        cc_error(cc, 0, "section name table overflow");
        free(data);
        return -1;
    }
    for (int i = 0; i < nextra; i++) {
        extra[i].sh_name = shstr_append(shstr, 4096, &shstr_len, extra[i].name);
        if (extra[i].sh_name < 0) {
            cc_error(cc, 0, "section name table overflow");
            free(data);
            return -1;
        }
    }
    int sh_name_shstr = shstr_append(shstr, 4096, &shstr_len, ".shstrtab");
    if (sh_name_shstr < 0) {
        cc_error(cc, 0, "section name table overflow");
        free(data);
        return -1;
    }

    size_t shstrtab_index = 4 + (size_t)nextra;
    size_t shnum = 5 + (size_t)nextra;
    size_t max_falign = 16;
    for (int i = 0; i < nfsecs; i++)
        if (fsecs[i].align > max_falign) max_falign = fsecs[i].align;
    size_t text_off = align_up(64, max_falign);
    size_t data_off = align_up(text_off + text_len, max_dalign > 16 ? max_dalign : 16);
    size_t bss_off = align_up(data_off + data_len, max_balign > 16 ? max_balign : 16);
    size_t shstr_off = bss_off;
    size_t shoff = align_up(shstr_off + shstr_len, 8);
    size_t total = shoff + shnum * 64;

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
    write_le(elf + 60, shnum, 2); // e_shnum
    write_le(elf + 62, shstrtab_index, 2); // e_shstrndx

    if (text_len) memcpy(elf + text_off, cc->code, text_len);
    if (data_len) memcpy(elf + data_off, data, data_len);
    memcpy(elf + shstr_off, shstr, shstr_len);

    // Section headers
    uint8_t *sh = elf + shoff;
    // [1] .text
    write_le(sh + 64 + 0, (uint64_t)sh_name_text, 4);
    write_le(sh + 64 + 4, SHT_PROGBITS, 4);
    write_le(sh + 64 + 8, SHF_ALLOC | SHF_EXECINSTR, 8);
    write_le(sh + 64 + 16, text_base + (uint64_t)fsecs[0].off, 8);
    write_le(sh + 64 + 24, text_off + fsecs[0].off, 8);
    write_le(sh + 64 + 32, fsecs[0].len, 8);
    write_le(sh + 64 + 48, fsecs[0].align ? fsecs[0].align : 16, 8); // align
    // [2] .data
    write_le(sh + 128 + 0, (uint64_t)sh_name_data, 4);
    write_le(sh + 128 + 4, SHT_PROGBITS, 4);
    write_le(sh + 128 + 8, SHF_ALLOC | SHF_WRITE, 8);
    write_le(sh + 128 + 16, data_base + (uint64_t)dsecs[0].off, 8);
    write_le(sh + 128 + 24, data_off + dsecs[0].off, 8);
    write_le(sh + 128 + 32, dsecs[0].len, 8);
    write_le(sh + 128 + 48, dsecs[0].align ? dsecs[0].align : 16, 8);
    // [3] .bss (NOBITS; occupies no file bytes)
    write_le(sh + 192 + 0, (uint64_t)sh_name_bss, 4);
    write_le(sh + 192 + 4, SHT_NOBITS, 4);
    write_le(sh + 192 + 8, SHF_ALLOC | SHF_WRITE, 8);
    write_le(sh + 192 + 16, bss_base + (uint64_t)bsecs[0].off, 8);
    write_le(sh + 192 + 24, bss_off + bsecs[0].off, 8);
    write_le(sh + 192 + 32, bsecs[0].len, 8);
    write_le(sh + 192 + 48, bsecs[0].align ? bsecs[0].align : 16, 8);
    // Custom sections
    for (int i = 0; i < nextra; i++) {
        uint8_t *es = sh + (size_t)(4 + i) * 64;
        uint64_t addr = 0, foff = 0, flags = SHF_ALLOC;
        uint64_t stype = SHT_PROGBITS;
        if (extra[i].kind == 1) {
            flags |= SHF_EXECINSTR;
            addr = text_base + (uint64_t)extra[i].off;
            foff = text_off + extra[i].off;
        } else if (extra[i].kind == 2) {
            flags |= SHF_WRITE;
            addr = data_base + (uint64_t)extra[i].off;
            foff = data_off + extra[i].off;
        } else {
            flags |= SHF_WRITE;
            stype = SHT_NOBITS;
            addr = bss_base + (uint64_t)extra[i].off;
            foff = bss_off + extra[i].off;
        }
        write_le(es + 0, (uint64_t)extra[i].sh_name, 4);
        write_le(es + 4, stype, 4);
        write_le(es + 8, flags, 8);
        write_le(es + 16, addr, 8);
        write_le(es + 24, foff, 8);
        write_le(es + 32, extra[i].len, 8);
        write_le(es + 48, extra[i].align ? extra[i].align : 16, 8);
    }
    // .shstrtab
    uint8_t *ss = sh + shstrtab_index * 64;
    write_le(ss + 0, (uint64_t)sh_name_shstr, 4);
    write_le(ss + 4, SHT_STRTAB, 4);
    write_le(ss + 8, 0, 8);
    write_le(ss + 16, 0, 8);
    write_le(ss + 24, shstr_off, 8);
    write_le(ss + 32, shstr_len, 8);
    write_le(ss + 48, 1, 8);

    // Populate result.
    out->elf = elf;
    out->elf_len = total;
    out->entry = entry;
    out->text_addr = text_base;
    out->data_addr = data_base;
    out->text_len = text_len;
    out->data_len = data_len;
    out->bss_addr = bss_base;
    out->bss_len = bss_len;
    out->percore_len = cc->percore_cursor;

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
    memset(out->syms, 0, nsyms * sizeof(tinycc_symbol_t));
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
        symbol_t *fs = fn->sym;
        out->syms[si].binding = fs->is_weak ? 1 : 0;
        out->syms[si].visibility = fs->visibility;
        int flags = 0;
        if (fs->is_weak) flags |= TINYCC_SYM_WEAK;
        if (fs->must_check) flags |= TINYCC_SYM_MUST_CHECK;
        if (fs->naked) flags |= TINYCC_SYM_NAKED;
        if (fs->interrupt) flags |= TINYCC_SYM_INTERRUPT;
        if (fs->is_export) flags |= TINYCC_SYM_EXPORT;
        if (fs->is_entry) flags |= TINYCC_SYM_ENTRY;
        out->syms[si].flags = flags;
        if (fs->section[0] != 0) {
            int k = 0;
            while (fs->section[k] != 0 && k < 31) {
                out->syms[si].section[k] = fs->section[k];
                k++;
            }
            out->syms[si].section[k] = 0;
        } else {
            int k = 0;
            const char *d = ".text";
            while (d[k] != 0 && k < 31) { out->syms[si].section[k] = d[k]; k++; }
            out->syms[si].section[k] = 0;
        }
        if (fs->export_name[0] != 0) {
            int k = 0;
            while (fs->export_name[k] != 0 && k < 31) {
                out->syms[si].export_name[k] = fs->export_name[k];
                k++;
            }
            out->syms[si].export_name[k] = 0;
        }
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
        if (g->in_bss == 2)
            out->syms[si].addr = (uint64_t)g->data_off;
        else
            out->syms[si].addr = (g->in_bss ? bss_base : data_base) + (uint64_t)g->data_off;
        out->syms[si].size = g->ty->size;
        out->syms[si].kind = 2;
        out->syms[si].binding = g->is_weak ? 1 : 0;
        out->syms[si].visibility = g->visibility;
        int flags = 0;
        if (g->is_weak) flags |= TINYCC_SYM_WEAK;
        if (g->is_export) flags |= TINYCC_SYM_EXPORT;
        if (g->is_percore) flags |= TINYCC_SYM_PERCORE;
        out->syms[si].flags = flags;
        if (g->section[0] != 0) {
            int k = 0;
            while (g->section[k] != 0 && k < 31) {
                out->syms[si].section[k] = g->section[k];
                k++;
            }
            out->syms[si].section[k] = 0;
        } else {
            const char *d = g->is_percore ? ".percore" : (g->in_bss ? ".bss" : ".data");
            int k = 0;
            while (d[k] != 0 && k < 31) { out->syms[si].section[k] = d[k]; k++; }
            out->syms[si].section[k] = 0;
        }
        if (g->export_name[0] != 0) {
            int k = 0;
            while (g->export_name[k] != 0 && k < 31) {
                out->syms[si].export_name[k] = g->export_name[k];
                k++;
            }
            out->syms[si].export_name[k] = 0;
        }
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
    free(cc->preprocessed);
    free(cc->toks);
    free(cc->code);
    free(cc->label_pos);
    free(cc->globals);
    free(cc->funcs);
    free(cc->strings);
    free(cc->fixups);
    free(cc->dfixes);
}

int tinycc_compile_ex(const char *src, uint64_t text_base,
                      tinycc_include_fn include_fn, void *include_ctx,
                      tinycc_result_t *out)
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
    cc.include_fn = include_fn;
    cc.include_ctx = include_ctx;
    (void)define_macro(&cc, "__TINYC__", "1", 0);
    (void)define_macro(&cc, "__ATOMIC_RELAXED", "0", 0);
    (void)define_macro(&cc, "__ATOMIC_CONSUME", "1", 0);
    (void)define_macro(&cc, "__ATOMIC_ACQUIRE", "2", 0);
    (void)define_macro(&cc, "__ATOMIC_RELEASE", "3", 0);
    (void)define_macro(&cc, "__ATOMIC_ACQ_REL", "4", 0);
    (void)define_macro(&cc, "__ATOMIC_SEQ_CST", "5", 0);

    int rc = 0;
    if (preprocess_source(&cc) != 0) {
        rc = -1;
    } else if (lex_source(&cc) != 0) {
        rc = -1;
    } else if (parse_toplevel(&cc) != 0) {
        rc = -1;
    }
    if (rc == 0 && emit_elf(&cc, text_base, out) != 0) {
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

int tinycc_compile_at(const char *src, uint64_t text_base, tinycc_result_t *out)
{
    return tinycc_compile_ex(src, text_base, NULL, NULL, out);
}

int tinycc_compile(const char *src, tinycc_result_t *out)
{
    return tinycc_compile_at(src, 0x400000ULL, out);
}
