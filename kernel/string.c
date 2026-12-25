#include "string.h"
#include "arch.h"

/* Align bulk copy/fill routines so hot loops never straddle a 4 KiB page
 * boundary (which breaks QEMU TCG direct TB chaining via goto_tb). */
__attribute__((aligned(1024)))
void *memcpy(void *dst, const void *src, size_t n) {
#if defined(ARCH_LOONGARCH64)
    if (__builtin_expect(n >= 256, 0)) {
        return arch_fast_memcpy(dst, src, n);
    }
#endif
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    if (n >= 32) {
        /* Align destination to 8 bytes */
        while (((uintptr_t)d & 7UL) != 0) {
            *d++ = *s++;
            n--;
        }
        uint64_t *d8 = (uint64_t *)d;
        unsigned mis = (unsigned)((uintptr_t)s & 7UL);
        if (mis == 0) {
            const uint64_t *s8 = (const uint64_t *)s;
            while (n >= 128) {
                d8[0]  = s8[0];  d8[1]  = s8[1];
                d8[2]  = s8[2];  d8[3]  = s8[3];
                d8[4]  = s8[4];  d8[5]  = s8[5];
                d8[6]  = s8[6];  d8[7]  = s8[7];
                d8[8]  = s8[8];  d8[9]  = s8[9];
                d8[10] = s8[10]; d8[11] = s8[11];
                d8[12] = s8[12]; d8[13] = s8[13];
                d8[14] = s8[14]; d8[15] = s8[15];
                d8 += 16;
                s8 += 16;
                n -= 128;
            }
            while (n >= 8) {
                *d8++ = *s8++;
                n -= 8;
            }
            d = (uint8_t *)d8;
            s = (const uint8_t *)s8;
        } else if (n >= 16) {
            /* Little-endian word-shift copy using strictly 8-byte aligned loads/stores */
            const uint64_t *s8 = (const uint64_t *)(s - mis);
            unsigned sh_lo = mis * 8;
            unsigned sh_hi = 64 - sh_lo;
            uint64_t w0 = *s8++;
            while (n >= 72) {
                uint64_t w1 = s8[0], w2 = s8[1], w3 = s8[2], w4 = s8[3];
                uint64_t w5 = s8[4], w6 = s8[5], w7 = s8[6], w8 = s8[7];
                d8[0] = (w0 >> sh_lo) | (w1 << sh_hi);
                d8[1] = (w1 >> sh_lo) | (w2 << sh_hi);
                d8[2] = (w2 >> sh_lo) | (w3 << sh_hi);
                d8[3] = (w3 >> sh_lo) | (w4 << sh_hi);
                d8[4] = (w4 >> sh_lo) | (w5 << sh_hi);
                d8[5] = (w5 >> sh_lo) | (w6 << sh_hi);
                d8[6] = (w6 >> sh_lo) | (w7 << sh_hi);
                d8[7] = (w7 >> sh_lo) | (w8 << sh_hi);
                w0 = w8;
                d8 += 8;
                s8 += 8;
                n -= 64;
            }
            while (n >= 16) {
                uint64_t w1 = *s8++;
                *d8++ = (w0 >> sh_lo) | (w1 << sh_hi);
                w0 = w1;
                n -= 8;
            }
            d = (uint8_t *)d8;
            s = (const uint8_t *)s8 - (8 - mis);
        }
    } else if (n >= 8 && ((((uintptr_t)d | (uintptr_t)s) & 7UL) == 0)) {
        uint64_t *d8 = (uint64_t *)d;
        const uint64_t *s8 = (const uint64_t *)s;
        while (n >= 8) {
            *d8++ = *s8++;
            n -= 8;
        }
        d = (uint8_t *)d8;
        s = (const uint8_t *)s8;
    }
    while (n--) {
        *d++ = *s++;
    }
    return dst;
}

void *memmove(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    if (d == s || n == 0) return dst;
    if (d < s || d >= s + n) {
        return memcpy(dst, src, n);
    }
    d += n;
    s += n;
    while (n--) {
        *--d = *--s;
    }
    return dst;
}

__attribute__((aligned(512)))
void *memset(void *dst, int c, size_t n) {
#if defined(ARCH_LOONGARCH64)
    if (__builtin_expect(n >= 256, 0)) {
        return arch_fast_memset(dst, c, n);
    }
#elif defined(ARCH_RISCV64)
    if (__builtin_expect(c == 0 && n >= 128 && g_rv_has_cboz != 0, 0)) {
        return arch_fast_zero(dst, n);
    }
#endif
    uint8_t *d = (uint8_t *)dst;
    uint8_t b = (uint8_t)c;
    if (n >= 16) {
        while (((uintptr_t)d & 7UL) != 0) {
            *d++ = b;
            n--;
        }
        uint64_t w = (uint64_t)b;
        w |= w << 8;
        w |= w << 16;
        w |= w << 32;
        uint64_t *d8 = (uint64_t *)d;
        while (n >= 128) {
            d8[0]  = w; d8[1]  = w; d8[2]  = w; d8[3]  = w;
            d8[4]  = w; d8[5]  = w; d8[6]  = w; d8[7]  = w;
            d8[8]  = w; d8[9]  = w; d8[10] = w; d8[11] = w;
            d8[12] = w; d8[13] = w; d8[14] = w; d8[15] = w;
            d8 += 16;
            n -= 128;
        }
        while (n >= 8) {
            *d8++ = w;
            n -= 8;
        }
        d = (uint8_t *)d8;
    }
    while (n--) {
        *d++ = b;
    }
    return dst;
}

int memcmp(const void *a, const void *b, size_t n) {
    const uint8_t *p = (const uint8_t *)a;
    const uint8_t *q = (const uint8_t *)b;
    if (n >= 8 && ((((uintptr_t)p | (uintptr_t)q) & 7UL) == 0)) {
        const uint64_t *p8 = (const uint64_t *)p;
        const uint64_t *q8 = (const uint64_t *)q;
        while (n >= 8) {
            if (*p8 != *q8) break;
            p8++;
            q8++;
            n -= 8;
        }
        p = (const uint8_t *)p8;
        q = (const uint8_t *)q8;
    }
    while (n--) {
        if (*p != *q) return (int)*p - (int)*q;
        p++;
        q++;
    }
    return 0;
}

size_t strlen(const char *s) {
    const char *p = s;
    while (*p) p++;
    return (size_t)(p - s);
}

size_t strnlen(const char *s, size_t maxlen) {
    size_t i = 0;
    while (i < maxlen && s[i]) i++;
    return i;
}

int strcmp(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return (int)(uint8_t)*a - (int)(uint8_t)*b;
}

int strncmp(const char *a, const char *b, size_t n) {
    while (n && *a && *a == *b) { a++; b++; n--; }
    return n ? ((int)(uint8_t)*a - (int)(uint8_t)*b) : 0;
}

char *strcpy(char *dst, const char *src) {
    char *r = dst;
    while ((*dst++ = *src++) != '\0') {}
    return r;
}

char *strncpy(char *dst, const char *src, size_t n) {
    char *r = dst;
    while (n && (*dst = *src) != '\0') { dst++; src++; n--; }
    while (n--) *dst++ = '\0';
    return r;
}

char *strchr(const char *s, int c) {
    char ch = (char)c;
    while (*s) {
        if (*s == ch) return (char *)s;
        s++;
    }
    return ch == '\0' ? (char *)s : NULL;
}

char *strrchr(const char *s, int c) {
    const char *last = NULL;
    char ch = (char)c;
    while (*s) {
        if (*s == ch) last = s;
        s++;
    }
    if (ch == '\0') return (char *)s;
    return (char *)last;
}

char *strstr(const char *haystack, const char *needle) {
    if (!*needle) return (char *)haystack;
    size_t nlen = strlen(needle);
    for (; *haystack; haystack++) {
        if (*haystack == *needle && strncmp(haystack, needle, nlen) == 0) {
            return (char *)haystack;
        }
    }
    return NULL;
}
