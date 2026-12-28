// The few library functions needed, used by both kernel and shell.
#include "os.h"

void *memset(void *dst, int c, size_t n) {
    char *d = dst;
    while (n--)
        *d++ = c;
    return dst;
}

void *memcpy(void *dst, const void *src, size_t n) {
    char *d = dst;
    const char *s = src;
    while (n--)
        *d++ = *s++;
    return dst;
}

// Like memcpy, but also works when the two areas overlap.
void *memmove(void *dst, const void *src, size_t n) {
    char *d = dst;
    const char *s = src;
    if (d < s)
        return memcpy(dst, src, n);
    while (n--)
        d[n] = s[n];
    return dst;
}

size_t strlen(const char *s) {
    size_t n = 0;
    while (s[n])
        n++;
    return n;
}

int strcmp(const char *a, const char *b) {
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return (unsigned char)*a - (unsigned char)*b;
}

static void print_number(unsigned value, unsigned base) {
    if (value >= base)
        print_number(value / base, base);
    putchar("0123456789abcdef"[value % base]);
}

// Reduced printf: it only understands %s, %d and %x.
void printf(const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    for (; *fmt; fmt++) {
        if (*fmt != '%') {
            putchar(*fmt);
            continue;
        }

        switch (*++fmt) {
            case 's':
                for (const char *s = va_arg(args, const char *); *s; s++)
                    putchar(*s);
                break;
            case 'd': {
                int value = va_arg(args, int);
                if (value < 0)
                    putchar('-');
                print_number(value < 0 ? -(unsigned)value : (unsigned)value, 10);
                break;
            }
            case 'x':
                print_number(va_arg(args, unsigned), 16);
                break;
        }
    }
    va_end(args);
}
