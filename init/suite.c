// SPDX-License-Identifier: GPL-2.0-only
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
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

struct group {
    const char *root;
    const char *script;
    const char *scope;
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

static int run_in_namespace(void *data)
{
    const struct group *group = data;
    pid_t child;

    if (setup_test_root(group->root) < 0) {
        perror("CSCC: prepare test root");
        return 125;
    }
    if (!strcmp(group->script, "ltp_testcode.sh") &&
        access("/ltp/testcases/bin", X_OK) == 0)
        return run_ltp(group->scope);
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

static int run_group(struct group *group, int timeout_ms)
{
    int flags = CLONE_NEWNS | CLONE_NEWNET | CLONE_NEWIPC | CLONE_NEWUTS;
    int64_t start = monotonic_ms();

    printf("CSCC: BEGIN %s/%s\\n", group->scope, group->script);
    int status = run_isolated(run_in_namespace, group, flags, timeout_ms);
    printf("CSCC: END %s/%s code=%d ms=%lld\\n", group->scope, group->script,
           status, (long long)(monotonic_ms() - start));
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
                    struct group group = { .root = root, .script = name, .scope = scopes[i] };
                    int timeout_ms = is_ltp ? 3600000 : 1200000;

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
