// Copyright (c) 2026 Himanshu Goel
// MIT License
//
// Minimal freestanding runtime declarations/definitions for TinyCC itself.
// Written in the C subset TinyCC accepts, so the same header works when the
// compiler is cross-built by host Clang and when it compiles its own source.
#ifndef CARDINAL_TINYCC_RT_H
#define CARDINAL_TINYCC_RT_H

typedef unsigned char uint8_t;
typedef unsigned short uint16_t;
typedef unsigned int uint32_t;
typedef unsigned long uint64_t;
typedef signed char int8_t;
typedef signed short int16_t;
typedef signed int int32_t;
typedef signed long int64_t;

typedef unsigned long size_t;
typedef long intptr_t;
typedef unsigned long uintptr_t;

#ifndef _STDBOOL_H_
typedef _Bool bool;
#define true 1
#define false 0
#endif
#ifndef NULL
#define NULL ((void *)0)
#endif

void *malloc(size_t size);
void *realloc(void *ptr, size_t size);
void free(void *ptr);
void *memset(void *s, int c, size_t n);
void *memcpy(void *dest, const void *src, size_t n);
int memcmp(const void *a, const void *b, size_t n);
size_t strlen(const char *s);
int strcmp(const char *a, const char *b);
int strncmp(const char *a, const char *b, size_t n);

// ELF constants used by TinyCC's direct ELF writer.
#define ET_EXEC 2
#define EM_x86_64 62
#define EV_CURRENT 1
#define SHT_PROGBITS 1
#define SHT_STRTAB 3
#define SHT_NOBITS 8
#define SHF_WRITE 0x1
#define SHF_ALLOC 0x2
#define SHF_EXECINSTR 0x4

#endif
