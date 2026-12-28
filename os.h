// TariscOS: definitions shared by the kernel and the user program.
#pragma once

// "Freestanding" headers: provided by the compiler, no libc needed.
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define OS_VERSION "1.0.0"
#define LINE_WIDTH 80

// File system: a few small files, all in a single directory.
#define FILES_MAX 8
#define FILE_NAME_MAX 100   // including the '\0' terminator
#define FILE_DATA_MAX 1024

// System calls: the only way the user program talks to the kernel.
enum {
    SYS_PUTCHAR = 1,
    SYS_GETCHAR,
    SYS_EXIT,
    SYS_SHUTDOWN,
    SYS_READFILE,
    SYS_WRITEFILE,
    SYS_TOUCH,
    SYS_REMOVE,
    SYS_LIST,
    SYS_INFO,
};

// lib.c
void *memset(void *dst, int c, size_t n);
void *memcpy(void *dst, const void *src, size_t n);
void *memmove(void *dst, const void *src, size_t n);
size_t strlen(const char *s);
int strcmp(const char *a, const char *b);
void printf(const char *fmt, ...);

// Defined differently by kernel.c (asks the firmware) and shell.c (syscall).
void putchar(char ch);
