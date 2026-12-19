// Freestanding libc subset for reader_text.c on wasm32. Never on the IDF path.
#pragma once
#include <stddef.h>
static inline void *memcpy(void *dest, const void *src, size_t n)
{
    return __builtin_memcpy(dest, src, n);
}
static inline void *memset(void *dest, int c, size_t n)
{
    return __builtin_memset(dest, c, n);
}
static inline int memcmp(const void *a, const void *b, size_t n)
{
    const unsigned char *x = a, *y = b;
    for (size_t i = 0; i < n; ++i) if (x[i] != y[i]) return x[i] - y[i];
    return 0;
}
static inline size_t strlen(const char *s)
{
    size_t n = 0;
    while (s[n]) ++n;
    return n;
}
