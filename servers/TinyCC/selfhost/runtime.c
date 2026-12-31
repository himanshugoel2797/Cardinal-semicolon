// Copyright (c) 2026 Himanshu Goel
// MIT License
//
// Freestanding runtime for TinyCC compiled by TinyCC. The heap is a fixed
// region mapped by the bootstrap test (or the host test loader); no libc or
// kernel allocator is required, so this is valid input to TinyCC itself.

#include "tinycc_rt.h"
#include "tinycc_selfhost.h"

#define SH_HEAP_BASE ((unsigned char *)TINYCC_SH_HEAP_BASE)
#define SH_HEAP_SIZE ((size_t)TINYCC_SH_HEAP_SIZE)

typedef struct sh_block {
    size_t size;
    struct sh_block *next;
    size_t used;
    size_t pad;
} sh_block_t;

static sh_block_t *sh_head = NULL;
static size_t sh_used_total = 0;
static size_t sh_peak_total = 0;

static void sh_heap_init(void)
{
    if (sh_head != NULL)
        return;
    sh_head = (sh_block_t *)SH_HEAP_BASE;
    sh_head->size = SH_HEAP_SIZE - sizeof(sh_block_t);
    sh_head->next = NULL;
    sh_head->used = 0;
    sh_head->pad = 0;
}

static void sh_split(sh_block_t *b, size_t size)
{
    sh_block_t *nb = (sh_block_t *)((unsigned char *)(b + 1) + size);
    nb->size = b->size - size - sizeof(sh_block_t);
    nb->next = b->next;
    nb->used = 0;
    nb->pad = 0;
    b->next = nb;
    b->size = size;
}

void *malloc(size_t size)
{
    sh_heap_init();
    if (size == 0)
        size = 1;
    size = (size + 15) & ~(size_t)15;
    sh_block_t *b = sh_head;
    while (b != NULL) {
        if (!b->used && b->size >= size) {
            if (b->size >= size + sizeof(sh_block_t) + 32)
                sh_split(b, size);
            b->used = 1;
            sh_used_total += b->size;
            if (sh_used_total > sh_peak_total)
                sh_peak_total = sh_used_total;
            return (void *)(b + 1);
        }
        b = b->next;
    }
    return NULL;
}

void free(void *ptr)
{
    if (ptr == NULL)
        return;
    sh_block_t *b = ((sh_block_t *)ptr) - 1;
    if (!b->used)
        return;
    b->used = 0;
    if (sh_used_total >= b->size)
        sh_used_total -= b->size;
    if (b->next != NULL && !b->next->used) {
        b->size += sizeof(sh_block_t) + b->next->size;
        b->next = b->next->next;
    }
}

void *realloc(void *ptr, size_t size)
{
    if (ptr == NULL)
        return malloc(size);
    if (size == 0) {
        free(ptr);
        return NULL;
    }
    sh_block_t *b = ((sh_block_t *)ptr) - 1;
    size_t nsz = (size + 15) & ~(size_t)15;
    if (b->size >= nsz) {
        if (b->size >= nsz + sizeof(sh_block_t) + 32) {
            size_t old = b->size;
            sh_split(b, nsz);
            sh_used_total -= old - nsz;
        }
        return ptr;
    }
    void *n = malloc(size);
    if (n == NULL)
        return NULL;
    size_t copy = b->size < nsz ? b->size : nsz;
    memcpy(n, ptr, copy);
    free(ptr);
    return n;
}

void *memset(void *s, int c, size_t n)
{
    unsigned char *p = (unsigned char *)s;
    for (size_t i = 0; i < n; i++)
        p[i] = (unsigned char)c;
    return s;
}

void *memcpy(void *dest, const void *src, size_t n)
{
    unsigned char *d = (unsigned char *)dest;
    const unsigned char *s = (const unsigned char *)src;
    for (size_t i = 0; i < n; i++)
        d[i] = s[i];
    return dest;
}

int memcmp(const void *a, const void *b, size_t n)
{
    const unsigned char *x = (const unsigned char *)a;
    const unsigned char *y = (const unsigned char *)b;
    for (size_t i = 0; i < n; i++) {
        if (x[i] != y[i])
            return (int)x[i] - (int)y[i];
    }
    return 0;
}

size_t strlen(const char *s)
{
    size_t n = 0;
    while (s[n] != 0)
        n++;
    return n;
}

int strcmp(const char *a, const char *b)
{
    while (*a != 0 && *a == *b) {
        a++;
        b++;
    }
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

int strncmp(const char *a, const char *b, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        if (a[i] != b[i])
            return (int)(unsigned char)a[i] - (int)(unsigned char)b[i];
        if (a[i] == 0)
            break;
    }
    return 0;
}
