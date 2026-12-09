// SPDX-License-Identifier: GPL-2.0-only
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "runtime.h"
#include "suite.h"
#include "supervise.h"

static const char script_suffix[] = "_testcode.sh";
static const char *const scopes[] = { "root", "musl", "glibc" };
static const int ltp_default_timeout_ms = 3600000;

struct group {
    const char *root;
    const char *script;
    const char *scope;
    int64_t deadline_ms;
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

/* The release image stores these nested scripts without an execute bit. */
static int enable_script(const char *path)
{
    struct stat st;

    if (stat(path, &st) == 0 && S_ISREG(st.st_mode) && !(st.st_mode & S_IXUSR))
        return chmod(path, (st.st_mode & 07777) | S_IXUSR);
    return 0;
}

static int enable_helper_scripts(const char *group)
{
    if (!strcmp(group, "basic_testcode.sh"))
        return enable_script("/basic/run-all.sh");
    if (!strcmp(group, "unixbench_testcode.sh")) {
        if (enable_script("/multi.sh") < 0)
            return -1;
        return enable_script("/tst.sh");
    }
    return 0;
}

static int run_in_namespace(void *data)
{
    const struct group *group = data;
    pid_t child;

    if (setup_test_root(group->root, group->script) < 0) {
        perror("CSCC: prepare test root");
        return 125;
    }
    if (!strcmp(group->script, "ltp_testcode.sh") &&
        access("/ltp/testcases/bin", X_OK) == 0)
        return run_ltp(group->scope, group->deadline_ms);
    if (enable_helper_scripts(group->script) < 0) {
        perror("CSCC: enable execution of a test helper");
        return 125;
    }
    if (!strcmp(group->script, "lmbench_testcode.sh") && setup_lmbench() < 0) {
        perror("CSCC: prepare lmbench helpers");
        return 125;
    }
    if (!strcmp(group->script, "netperf_testcode.sh") &&
        setup_ipv4_service_address() < 0) {
        perror("CSCC: prepare netperf IPv4 address");
        return 125;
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

static int run_group(struct group *group, int timeout_ms)
{
    int flags = CLONE_NEWNS | CLONE_NEWNET | CLONE_NEWIPC | CLONE_NEWUTS;
    int64_t start = monotonic_ms();

    group->deadline_ms = start + timeout_ms;
    printf("CSCC: BEGIN %s/%s\n", group->scope, group->script);
    int status = run_isolated(run_in_namespace, group, flags, timeout_ms);
    printf("CSCC: END %s/%s code=%d ms=%lld\n", group->scope, group->script,
           status, (long long)(monotonic_ms() - start));
    return status;
}

struct run_options {
    const char *groups;
    int ltp_timeout_ms;
};

static struct run_options read_run_options(void)
{
    static const char groups_key[] = "cscc.groups=";
    static const char ltp_key[] = "cscc.ltp_group_seconds=";
    static char line[4096];
    struct run_options options = { .ltp_timeout_ms = ltp_default_timeout_ms };
    FILE *file = fopen("/proc/cmdline", "r");
    char *word;
    char *save;
    char *read_line;

    if (!file)
        return options;
    read_line = fgets(line, sizeof(line), file);
    fclose(file);
    if (!read_line)
        return options;
    for (word = strtok_r(line, " \n", &save); word; word = strtok_r(NULL, " \n", &save)) {
        if (!options.groups && !strncmp(word, groups_key, sizeof(groups_key) - 1))
            options.groups = word + sizeof(groups_key) - 1;
        if (!strncmp(word, ltp_key, sizeof(ltp_key) - 1)) {
            const char *value = word + sizeof(ltp_key) - 1;
            char *end;
            long seconds = strtol(value, &end, 10);

            if (end != value && !*end && seconds > 0 && seconds <= INT_MAX / 1000)
                options.ltp_timeout_ms = (int)seconds * 1000;
            else
                fprintf(stderr, "CSCC: invalid LTP group limit %s\n", value);
        }
    }
    return options;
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

enum stage {
    STANDARD,
    LMBENCH,
    UNIXBENCH,
    LTP,
    STAGE_COUNT
};

static enum stage stage_of(const char *script)
{
    if (!strcmp(script, "lmbench_testcode.sh"))
        return LMBENCH;
    if (!strcmp(script, "unixbench_testcode.sh"))
        return UNIXBENCH;
    if (!strcmp(script, "ltp_testcode.sh"))
        return LTP;
    return STANDARD;
}

int run_suites(void)
{
    const struct run_options options = read_run_options();
    unsigned completed = 0;
    unsigned failed = 0;

    if (options.groups)
        printf("CSCC: selected groups %s\n", options.groups);
    if (options.ltp_timeout_ms != ltp_default_timeout_ms)
        printf("CSCC: LTP group limit %d seconds\n", options.ltp_timeout_ms / 1000);

    /* Keep the standard groups for both libcs ahead of the long benchmarks. */
    for (enum stage stage = STANDARD; stage < STAGE_COUNT; ++stage) {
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

                if (stage == stage_of(name) && (scripts[j]->d_type == DT_REG ||
                    scripts[j]->d_type == DT_UNKNOWN) && selected(name, options.groups)) {
                    struct group group = { .root = root, .script = name, .scope = scopes[i] };
                    int timeout_ms = stage == LTP ? options.ltp_timeout_ms : 1200000;

                    ++completed;
                    if (run_group(&group, timeout_ms) != 0)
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
