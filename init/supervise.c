// SPDX-License-Identifier: GPL-2.0-only
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "supervise.h"

int64_t monotonic_ms(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

int wait_status(pid_t child)
{
    int status;

    while (waitpid(child, &status, 0) < 0) {
        if (errno != EINTR)
            return 125;
    }
    if (WIFEXITED(status))
        return WEXITSTATUS(status);
    return WIFSIGNALED(status) ? 128 + WTERMSIG(status) : 125;
}

static int wait_with_timeout(pid_t child, int timeout_ms)
{
    struct pollfd fd = { .fd = (int)syscall(SYS_pidfd_open, child, 0), .events = POLLIN };
    int64_t end = monotonic_ms() + timeout_ms;
    int result = -1;

    if (fd.fd >= 0) {
        do {
            int64_t remaining = end - monotonic_ms();

            result = poll(&fd, 1, remaining > 0 ? (int)remaining : 0);
        } while (result < 0 && errno == EINTR);
        close(fd.fd);
    }
    if (result > 0)
        return wait_status(child);

    if (result < 0)
        perror("CSCC: wait for test namespace");
    kill(child, SIGKILL);
    wait_status(child);
    return result == 0 ? 124 : 125;
}

int run_isolated(int (*job)(void *), void *arg, int namespaces, int timeout_ms)
{
    const size_t stack_size = 1024 * 1024;
    void *stack = mmap(NULL, stack_size, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_STACK, -1, 0);

    if (stack == MAP_FAILED) {
        perror("CSCC: allocate namespace stack");
        return 125;
    }

    /* Exiting the inner PID 1 makes the kernel reap every descendant. */
    pid_t child = clone(job, (char *)stack + stack_size,
                        namespaces | CLONE_NEWPID | SIGCHLD, arg);
    int status = 125;

    if (child < 0)
        perror("CSCC: clone test namespace");
    else
        status = wait_with_timeout(child, timeout_ms);
    munmap(stack, stack_size);
    return status;
}
