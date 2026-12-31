// Copyright (c) 2026 Himanshu Goel
// MIT License
#ifndef CARDINAL_FORTH_H
#define CARDINAL_FORTH_H

#include <stddef.h>
#include <stdint.h>

// Forth -- a tiny in-OS interactive stack language runtime (~600 lines). It is
// a third self-hosting-adjacent experiment: instead of shipping a native
// compiler, the OS ships a small extensible language runtime that can define
// new words (including control-flow/compiler words) at runtime.

typedef struct forth forth_t;

forth_t *forth_create(void);
void forth_destroy(forth_t *f);

// Evaluate a NUL-terminated Forth source string. Returns 0 on success, -1 on
// error (see forth_error()).
int forth_eval(forth_t *f, const char *src);

int forth_depth(forth_t *f);
int64_t forth_pop(forth_t *f);
const char *forth_output(forth_t *f, int *len);
void forth_clear_output(forth_t *f);
const char *forth_error(forth_t *f);

#endif
