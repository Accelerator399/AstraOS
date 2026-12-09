// SPDX-License-Identifier: GPL-2.0-only
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "runtime.h"
#include "suite.h"

static const char script_suffix[] = "_testcode.sh";
static const char *const scopes[] = { "root", "musl", "glibc" };

struct group {
    const char *root;
    const char *script;
};

int is_test_script(const char *name)
{
    size_t len = strlen(name);
    size_t suffix_len = sizeof(script_suffix) - 1;

    return len > suffix_len && !strcmp(name + len - suffix_len, script_suffix) &&
           strspn(name, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") ==
               len - sizeof(".sh") + 1;
}

static int script_entry(const struct dirent *entry)
{
    return is_test_script(entry->d_name);
}

static int64_t monotonic_ms(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static int wait_status(pid_t child)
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

static int run_in_namespace(void *data)
{
    const struct group *group = data;
    pid_t child;

    if (setup_test_root(group->root) < 0) {
        perror("CSCC: prepare test root");
        return 125;
    }
    /*
     * pre-20250615 stores this nested shebang script with mode 0644.
     * The outer script invokes it by pathname, so restore owner execute.
     */
    if (!strcmp(group->script, "basic_testcode.sh")) {
        struct stat st;

        if (stat("/basic/run-all.sh", &st) == 0 && S_ISREG(st.st_mode) &&
            !(st.st_mode & S_IXUSR) &&
            chmod("/basic/run-all.sh", (st.st_mode & 07777) | S_IXUSR) < 0) {
            perror("CSCC: enable execution of basic/run-all.sh");
            return 125;
        }
    }
    child = fork();
    if (child < 0) {
        perror("CSCC: fork test script");
        return 125;
    }
    if (child == 0) {
        if (access("/busybox", X_OK) == 0)
            execl("/busybox", "busybox", "sh", group->script, (char *)NULL);
        else
            execl("/bin/sh", "sh", group->script, (char *)NULL);
        perror("CSCC: execute test script");
        _exit(126);
    }
    return wait_status(child);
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

static int run_group(struct group *group, const char *scope, int timeout_ms)
{
    const size_t stack_size = 1024 * 1024;
    void *stack = mmap(NULL, stack_size, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_STACK, -1, 0);
    int64_t start = monotonic_ms();
    int status = 125;

    printf("CSCC: BEGIN %s/%s\n", scope, group->script);
    if (stack == MAP_FAILED) {
        perror("CSCC: allocate namespace stack");
    } else {
        int flags = CLONE_NEWPID | CLONE_NEWNS | CLONE_NEWNET |
                    CLONE_NEWIPC | CLONE_NEWUTS | SIGCHLD;
        pid_t child = clone(run_in_namespace, (char *)stack + stack_size, flags, group);

        if (child < 0)
            perror("CSCC: clone test namespace");
        else
            status = wait_with_timeout(child, timeout_ms);
        munmap(stack, stack_size);
    }
    printf("CSCC: END %s/%s code=%d ms=%lld\n", scope, group->script, status,
           (long long)(monotonic_ms() - start));
    return status;
}

static const char *group_filter(void)
{
    static char line[4096];
    FILE *file = fopen("/proc/cmdline", "r");
    char *word;
    char *save;
    char *read_line;

    if (!file)
        return NULL;
    read_line = fgets(line, sizeof(line), file);
    fclose(file);
    if (!read_line)
        return NULL;
    for (word = strtok_r(line, " \n", &save); word; word = strtok_r(NULL, " \n", &save))
        if (!strncmp(word, "cscc.groups=", sizeof("cscc.groups=") - 1))
            return word + sizeof("cscc.groups=") - 1;
    return NULL;
}

static int selected(const char *script, const char *filter)
{
    size_t name_len = strlen(script) - (sizeof(script_suffix) - 1);

    if (!filter)
        return 1;
    while (*filter) {
        size_t len = strcspn(filter, ",");

        if (len == name_len && !strncmp(script, filter, len))
            return 1;
        filter += len;
        if (*filter == ',')
            ++filter;
    }
    return 0;
}

int run_suites(void)
{
    const char *filter = group_filter();
    unsigned completed = 0;
    unsigned failed = 0;

    if (filter)
        printf("CSCC: selected groups %s\n", filter);

    /* Run the short/standard groups for both libcs before the long LTP sets. */
    for (int run_ltp = 0; run_ltp <= 1; ++run_ltp) {
        for (size_t i = 0; i < sizeof(scopes) / sizeof(scopes[0]); ++i) {
            char root[sizeof(SUITE_MOUNT) + sizeof("/glibc")];
            struct dirent **scripts;
            int count;

            if (i == 0)
                snprintf(root, sizeof(root), "%s", SUITE_MOUNT);
            else
                snprintf(root, sizeof(root), "%s/%s", SUITE_MOUNT, scopes[i]);

            count = scandir(root, &scripts, script_entry, alphasort);
            if (count < 0) {
                if (errno != ENOENT) {
                    perror("CSCC: scan test scripts");
                    ++failed;
                }
                continue;
            }
            for (int j = 0; j < count; ++j) {
                const char *name = scripts[j]->d_name;
                int is_ltp = !strcmp(name, "ltp_testcode.sh");

                if (run_ltp == is_ltp && (scripts[j]->d_type == DT_REG ||
                    scripts[j]->d_type == DT_UNKNOWN) && selected(name, filter)) {
                    struct group group = { .root = root, .script = name };
                    int timeout_ms = is_ltp ? 3600000 : 1200000;

                    ++completed;
                    if (run_group(&group, scopes[i], timeout_ms) != 0)
                        ++failed;
                }
                free(scripts[j]);
            }
            free(scripts);
        }
    }
    printf("CSCC: SUMMARY groups=%u failed=%u\n", completed, failed);
    return completed && !failed ? 0 : -1;
}
