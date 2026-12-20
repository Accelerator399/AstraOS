#ifndef ASTRA_CONSOLE_H
#define ASTRA_CONSOLE_H

#include "types.h"

void     console_init(void);
void     console_putc(char c);
void     console_write(const char *s, size_t len);
uint64_t console_user_bytes(void);
int    kprintf(const char *fmt, ...);
int    ksnprintf(char *buf, size_t size, const char *fmt, ...);
void   kpanic(const char *fmt, ...) __attribute__((noreturn));
size_t dmesg_read(char *buf, size_t max_len);

#define ASSERT(cond) do { \
    if (UNLIKELY(!(cond))) { \
        kpanic("ASSERT FAILED at %s:%d: %s", __FILE__, __LINE__, #cond); \
    } \
} while (0)

#endif /* ASTRA_CONSOLE_H */
