#include "console.h"
#include "arch.h"
#include "string.h"

#define DMESG_BUF_SIZE 16384

static char        dmesg_buf[DMESG_BUF_SIZE];
static size_t      dmesg_head = 0;
static size_t      dmesg_len  = 0;
static uint64_t    g_console_user_bytes = 0;
static kspinlock_t g_console_lock;

void console_init(void) {
    kspin_init(&g_console_lock);
    dmesg_head = 0;
    dmesg_len = 0;
    g_console_user_bytes = 0;
}

uint64_t console_user_bytes(void) {
    return g_console_user_bytes;
}

static void dmesg_record(char c) {
    dmesg_buf[dmesg_head] = c;
    dmesg_head = (dmesg_head + 1) % DMESG_BUF_SIZE;
    if (dmesg_len < DMESG_BUF_SIZE) dmesg_len++;
}

static void console_putc_unlocked(char c) {
    dmesg_record(c);
    arch_putc(c);
}

void console_putc(char c) {
    kspin_lock(&g_console_lock);
    console_putc_unlocked(c);
    kspin_unlock(&g_console_lock);
}

void console_write(const char *s, size_t len) {
    kspin_lock(&g_console_lock);
    g_console_user_bytes += len;
    for (size_t i = 0; i < len; i++) {
        arch_putc(s[i]);
    }
    kspin_unlock(&g_console_lock);
}

size_t dmesg_read(char *buf, size_t max_len) {
    kspin_lock(&g_console_lock);
    size_t n = MIN(dmesg_len, max_len);
    size_t start = (dmesg_head + DMESG_BUF_SIZE - dmesg_len) % DMESG_BUF_SIZE;
    for (size_t i = 0; i < n; i++) {
        buf[i] = dmesg_buf[(start + i) % DMESG_BUF_SIZE];
    }
    kspin_unlock(&g_console_lock);
    return n;
}

typedef struct fmt_out {
    char  *buf;
    size_t cap;
    size_t pos;
    bool   to_console;
} fmt_out_t;

static void out_char(fmt_out_t *o, char c) {
    if (o->to_console) {
        console_putc_unlocked(c);
    } else if (o->buf && o->pos + 1 < o->cap) {
        o->buf[o->pos] = c;
    }
    o->pos++;
}

static void out_str(fmt_out_t *o, const char *s, int width, bool left_align) {
    if (!s) s = "(null)";
    int len = (int)strlen(s);
    if (!left_align) {
        for (int i = len; i < width; i++) out_char(o, ' ');
    }
    for (int i = 0; i < len; i++) out_char(o, s[i]);
    if (left_align) {
        for (int i = len; i < width; i++) out_char(o, ' ');
    }
}

static void out_uint(fmt_out_t *o, uint64_t val, int base, bool upper,
                     int width, char pad, bool neg) {
    static const char *dig_lo = "0123456789abcdef";
    static const char *dig_hi = "0123456789ABCDEF";
    const char *dig = upper ? dig_hi : dig_lo;
    char tmp[32];
    int n = 0;
    if (val == 0) {
        tmp[n++] = '0';
    } else {
        while (val > 0) {
            tmp[n++] = dig[val % (uint64_t)base];
            val /= (uint64_t)base;
        }
    }
    int total = n + (neg ? 1 : 0);
    if (neg && pad == '0') out_char(o, '-');
    for (int i = total; i < width; i++) out_char(o, pad);
    if (neg && pad != '0') out_char(o, '-');
    while (n > 0) out_char(o, tmp[--n]);
}

static int kvformat(fmt_out_t *o, const char *fmt, __builtin_va_list ap) {
    while (*fmt) {
        if (*fmt != '%') {
            out_char(o, *fmt++);
            continue;
        }
        fmt++;
        bool left = false;
        char pad = ' ';
        int width = 0;
        if (*fmt == '-') { left = true; fmt++; }
        if (*fmt == '0') { pad = '0'; fmt++; }
        while (*fmt >= '0' && *fmt <= '9') {
            width = width * 10 + (*fmt - '0');
            fmt++;
        }
        int is_long = 0;
        while (*fmt == 'l' || *fmt == 'z') {
            if (*fmt == 'l') is_long++;
            else is_long = 2;
            fmt++;
        }
        switch (*fmt) {
        case '%':
            out_char(o, '%');
            break;
        case 'c':
            out_char(o, (char)__builtin_va_arg(ap, int));
            break;
        case 's':
            out_str(o, __builtin_va_arg(ap, const char *), width, left);
            break;
        case 'd':
        case 'i': {
            int64_t v = (is_long >= 1) ? __builtin_va_arg(ap, int64_t)
                                       : (int64_t)__builtin_va_arg(ap, int);
            if (v < 0) {
                out_uint(o, (uint64_t)(-(v + 1)) + 1ULL, 10, false, width, pad, true);
            } else {
                out_uint(o, (uint64_t)v, 10, false, width, pad, false);
            }
            break;
        }
        case 'u': {
            uint64_t v = (is_long >= 1) ? __builtin_va_arg(ap, uint64_t)
                                        : (uint64_t)__builtin_va_arg(ap, unsigned int);
            out_uint(o, v, 10, false, width, pad, false);
            break;
        }
        case 'o': {
            uint64_t v = (is_long >= 1) ? __builtin_va_arg(ap, uint64_t)
                                        : (uint64_t)__builtin_va_arg(ap, unsigned int);
            out_uint(o, v, 8, false, width, pad, false);
            break;
        }
        case 'x':
        case 'X': {
            uint64_t v = (is_long >= 1) ? __builtin_va_arg(ap, uint64_t)
                                        : (uint64_t)__builtin_va_arg(ap, unsigned int);
            out_uint(o, v, 16, *fmt == 'X', width, pad, false);
            break;
        }
        case 'p': {
            uint64_t v = (uint64_t)__builtin_va_arg(ap, void *);
            out_str(o, "0x", 0, false);
            out_uint(o, v, 16, false, width > 2 ? width - 2 : 0, '0', false);
            break;
        }
        default:
            out_char(o, '%');
            if (*fmt) out_char(o, *fmt);
            break;
        }
        if (*fmt) fmt++;
    }
    if (!o->to_console && o->buf && o->cap > 0) {
        size_t end = o->pos < o->cap ? o->pos : o->cap - 1;
        o->buf[end] = '\0';
    }
    return (int)o->pos;
}

int kprintf(const char *fmt, ...) {
    kspin_lock(&g_console_lock);
    fmt_out_t o = { .buf = NULL, .cap = 0, .pos = 0, .to_console = true };
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    int r = kvformat(&o, fmt, ap);
    __builtin_va_end(ap);
    kspin_unlock(&g_console_lock);
    return r;
}

int ksnprintf(char *buf, size_t size, const char *fmt, ...) {
    fmt_out_t o = { .buf = buf, .cap = size, .pos = 0, .to_console = false };
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    int r = kvformat(&o, fmt, ap);
    __builtin_va_end(ap);
    return r;
}

void kpanic(const char *fmt, ...) {
    arch_disable_irq();
    if (g_smp_online_cpus > 1U) {
        arch_send_ipi(cpu_id() ^ 1, IPI_STOP);
    }
    kspin_init(&g_console_lock); /* Bypass lock so panic always prints */
    fmt_out_t o = { .buf = NULL, .cap = 0, .pos = 0, .to_console = true };
    const char *hdr = "\n[AstraOS PANIC] ";
    while (*hdr) console_putc_unlocked(*hdr++);
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    kvformat(&o, fmt, ap);
    __builtin_va_end(ap);
    console_putc_unlocked('\n');
    arch_shutdown();
}
