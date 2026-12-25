#ifndef ASTRA_TYPES_H
#define ASTRA_TYPES_H

typedef signed char        int8_t;
typedef short              int16_t;
typedef int                int32_t;
typedef long long          int64_t;
typedef unsigned char      uint8_t;
typedef unsigned short     uint16_t;
typedef unsigned int       uint32_t;
typedef unsigned long long uint64_t;

typedef uint64_t size_t;
typedef int64_t  ssize_t;
typedef uint64_t uintptr_t;
typedef int64_t  intptr_t;
typedef int64_t  ptrdiff_t;
typedef int64_t  off_t;
typedef uint64_t paddr_t;
typedef uint64_t vaddr_t;
typedef int32_t  pid_t;
typedef uint32_t uid_t;
typedef uint32_t gid_t;
typedef uint32_t mode_t;
typedef uint64_t dev_t;
typedef uint64_t ino_t;
typedef uint32_t nlink_t;
typedef int64_t  time_t;
typedef int64_t  clock_t;

typedef _Bool bool;
#define true  1
#define false 0
#define NULL  ((void *)0)

#define PAGE_SHIFT 12
#define PAGE_SIZE  (1UL << PAGE_SHIFT)
#define PAGE_MASK  (~(PAGE_SIZE - 1UL))

#define ALIGN_UP(x, a)   (((x) + ((a) - 1UL)) & ~((a) - 1UL))
#define ALIGN_DOWN(x, a) ((x) & ~((a) - 1UL))
#define PAGE_ALIGN_UP(x)   ALIGN_UP((uint64_t)(x), PAGE_SIZE)
#define PAGE_ALIGN_DOWN(x) ALIGN_DOWN((uint64_t)(x), PAGE_SIZE)

#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define MAX(a, b) ((a) > (b) ? (a) : (b))
#define ARRAY_SIZE(x) (sizeof(x) / sizeof((x)[0]))
#define offsetof(type, member) __builtin_offsetof(type, member)

#define LIKELY(x)   __builtin_expect(!!(x), 1)
#define UNLIKELY(x) __builtin_expect(!!(x), 0)

static inline int astra_ctz64(uint64_t x) {
#if defined(ARCH_LOONGARCH64)
    return __builtin_ctzll(x);
#elif defined(__riscv_zbb)
    uint64_t r;
    asm("ctz %0, %1" : "=r"(r) : "r"(x));
    return (int)r;
#else
    static const uint8_t debruijn64[64] = {
         0,  1, 48,  2, 57, 49, 28,  3, 61, 58, 50, 42, 38, 29, 17,  4,
        62, 55, 59, 36, 53, 51, 43, 22, 45, 39, 33, 30, 24, 18, 12,  5,
        63, 47, 56, 27, 60, 41, 37, 16, 54, 35, 52, 21, 44, 32, 23, 11,
        46, 26, 40, 15, 34, 20, 31, 10, 25, 14, 19,  9, 13,  8,  7,  6
    };
    return (int)debruijn64[((x & (0ULL - x)) * 0x03F79D71B4CB0A89ULL) >> 58];
#endif
}

struct timespec {
    int64_t tv_sec;
    int64_t tv_nsec;
};

struct timeval {
    int64_t tv_sec;
    int64_t tv_usec;
};

struct tms {
    int64_t tms_utime;
    int64_t tms_stime;
    int64_t tms_cutime;
    int64_t tms_cstime;
};

struct utsname {
    char sysname[65];
    char nodename[65];
    char release[65];
    char version[65];
    char machine[65];
    char domainname[65];
};

struct rlimit {
    uint64_t rlim_cur;
    uint64_t rlim_max;
};

struct rusage {
    struct timeval ru_utime;
    struct timeval ru_stime;
    int64_t ru_maxrss;
    int64_t ru_ixrss;
    int64_t ru_idrss;
    int64_t ru_isrss;
    int64_t ru_minflt;
    int64_t ru_majflt;
    int64_t ru_nswap;
    int64_t ru_inblock;
    int64_t ru_oublock;
    int64_t ru_msgsnd;
    int64_t ru_msgrcv;
    int64_t ru_nsignals;
    int64_t ru_nvcsw;
    int64_t ru_nivcsw;
};

struct itimerval {
    struct timeval it_interval;
    struct timeval it_value;
};

#endif /* ASTRA_TYPES_H */
