// SPDX-License-Identifier: GPL-2.0-only
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <linux/loop.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

#include "suite.h"
#include "supervise.h"

#define LTP_BIN "/ltp/testcases/bin"

struct ltp_case {
    const char *program;
    const char *scratch;
};

static int ltp_entry(const struct dirent *entry)
{
    const char *name = entry->d_name;

    return name[0] != '.' &&
           name[strspn(name, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.+-")] == '\0';
}

static int select_ltp_shell(void)
{
    static const char busybox[] = "/busybox";
    static const char script[] = "#!/bin/ash\nexec /bin/ash \"$@\"\n";
    const ssize_t length = sizeof(script) - 1;
    char target[sizeof(busybox)];
    char temporary[] = "/bin/.cscc-sh-XXXXXX";

    /* Hush cannot read the caller-local variables used by LTP's timer. */
    if (readlink("/bin/sh", target, sizeof(target)) != sizeof(busybox) - 1 ||
        memcmp(target, busybox, sizeof(busybox) - 1) != 0 ||
        access("/bin/ash", X_OK) < 0)
        return 0;

    int fd = mkstemp(temporary);
    if (fd < 0)
        return -1;
    ssize_t written = write(fd, script, length);
    int status = -1;
    if (written == length && fchmod(fd, 0755) == 0)
        status = rename(temporary, "/bin/sh");
    int error = written >= 0 && written != length ? EIO : errno;
    close(fd);
    if (status < 0) {
        unlink(temporary);
        errno = error;
    }
    return status;
}

static int run_ltp_case(void *data)
{
    const struct ltp_case *test = data;
    const char *program = test->program;
    pid_t child;

    if (mount("proc", "/proc", "proc", 0, NULL) < 0 ||
        mount(test->scratch, "/tmp", NULL, MS_BIND, NULL) < 0 ||
        enable_loopback() < 0) {
        perror("CSCC: prepare LTP namespace");
        return 125;
    }
    child = fork();
    if (child < 0) {
        perror("CSCC: fork LTP case");
        return 125;
    }
    if (child == 0) {
        execl(program, program, (char *)NULL);
        int error = errno;

        /* BusyBox sh follows the standard shell ENOEXEC fallback. */
        if (error == ENOEXEC)
            execl("/bin/sh", "sh", program, (char *)NULL);
        perror(program);
        _exit(error == ENOENT ? 127 : 126);
    }
    return wait_status(child);
}

static int release_test_loops(dev_t disk)
{
    DIR *devices = opendir("/dev");
    struct dirent *entry;
    int failed = 0;

    if (!devices) {
        perror("CSCC: scan LTP loop devices");
        return -1;
    }
    /* The launcher FAT volume is backed by the initramfs. */
    while ((entry = readdir(devices)) != NULL) {
        const char *name = entry->d_name;
        char path[sizeof(entry->d_name) + sizeof("/dev/")];
        struct loop_info64 info;

        if (strncmp(name, "loop", 4) || !name[4] ||
            name[4 + strspn(name + 4, "0123456789")])
            continue;
        snprintf(path, sizeof(path), "/dev/%s", name);
        int fd = open(path, O_RDONLY | O_CLOEXEC);

        if (fd < 0)
            continue;
        if (ioctl(fd, LOOP_GET_STATUS64, &info) == 0 && info.lo_device == disk &&
            ioctl(fd, LOOP_CLR_FD, 0) < 0 && errno != ENXIO) {
            perror(path);
            failed = 1;
        }
        close(fd);
    }
    closedir(devices);
    return failed ? -1 : 0;
}

static int remove_scratch_entry(const char *path, const struct stat *st, int type,
                                struct FTW *position)
{
    (void)st;
    (void)type;
    (void)position;
    return remove(path);
}

static int open_ltp_cgroups(void)
{
    char directory[] = "/tmp/.cscc-cgroups-XXXXXX";

    if (!mkdtemp(directory))
        return -1;
    int status = mount("none", directory, "cgroup2", 0, NULL);
    int error = errno;
    int root = -1;

    if (status == 0) {
        root = open(directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        error = errno;
        /* The descriptor stays usable after hiding the mount from LTP. */
        if (umount2(directory, MNT_DETACH) < 0) {
            error = errno;
            if (root >= 0)
                close(root);
            root = -1;
        }
    }
    if (rmdir(directory) < 0 && root >= 0) {
        error = errno;
        close(root);
        root = -1;
    }
    errno = error;
    return root;
}

static int remove_cgroup_directory(const char *path, const struct stat *st, int type,
                                   struct FTW *position)
{
    (void)st;
    (void)position;
    return type == FTW_DP ? rmdir(path) : 0;
}

static int release_ltp_cgroups(int root)
{
    char path[64];

    /* The LTP library owns the /ltp subtree in the cgroup v2 hierarchy. */
    if (unlinkat(root, "ltp", AT_REMOVEDIR) == 0 || errno == ENOENT)
        return 0;
    if (errno != EBUSY && errno != ENOTEMPTY)
        return -1;
    snprintf(path, sizeof(path), "/proc/self/fd/%d/ltp", root);
    return nftw(path, remove_cgroup_directory, 16, FTW_DEPTH | FTW_PHYS | FTW_MOUNT);
}

static int read_vm_setting(const char *path)
{
    FILE *file = fopen(path, "re");
    int value;

    if (!file)
        return -1;
    int fields = fscanf(file, "%d", &value);
    int error = ferror(file) ? errno : EINVAL;

    fclose(file);
    if (fields == 1)
        return value;
    errno = error;
    return -1;
}

static int restore_vm_setting(const char *path, int saved)
{
    int current = read_vm_setting(path);

    if (current < 0)
        return -1;
    if (current == saved)
        return 0;

    FILE *file = fopen(path, "we");
    if (!file)
        return -1;
    int written = fprintf(file, "%d\n", saved);
    int error = errno;

    if (fclose(file) < 0)
        return -1;
    errno = error;
    return written < 0 ? -1 : 0;
}

static int run_with_scratch(const char *program, dev_t disk, int flags, int timeout,
                            int *environment_failed)
{
    static const char *const vm_settings[] = {
        "/proc/sys/vm/overcommit_memory",
        "/proc/sys/vm/min_free_kbytes",
    };
    char scratch[] = "/tmp/.cscc-ltp-XXXXXX";
    struct ltp_case test = { .program = program, .scratch = scratch };
    int status = 125;

    if (!mkdtemp(scratch)) {
        perror("CSCC: create LTP scratch");
        *environment_failed = 1;
        return status;
    }
    if (chmod(scratch, 01777) < 0) {
        perror("CSCC: set LTP scratch permissions");
        *environment_failed = 1;
    } else {
        int saved[sizeof(vm_settings) / sizeof(vm_settings[0])];

        for (size_t i = 0; i < sizeof(saved) / sizeof(saved[0]); ++i) {
            saved[i] = read_vm_setting(vm_settings[i]);
            if (saved[i] < 0 && errno != ENOENT) {
                perror(vm_settings[i]);
                *environment_failed = 1;
            }
        }
        status = run_isolated(run_ltp_case, &test, flags, timeout);
        /* These settings are VM-wide, and SIGKILL can bypass LTP cleanup. */
        for (size_t i = 0; i < sizeof(saved) / sizeof(saved[0]); ++i) {
            if (saved[i] >= 0 && restore_vm_setting(vm_settings[i], saved[i]) < 0) {
                perror(vm_settings[i]);
                *environment_failed = 1;
            }
        }
    }
    if (release_test_loops(disk) < 0)
        *environment_failed = 1;
    if (nftw(scratch, remove_scratch_entry, 16, FTW_DEPTH | FTW_PHYS | FTW_MOUNT) != 0) {
        perror("CSCC: remove LTP scratch");
        *environment_failed = 1;
    }
    return status;
}

int run_ltp(const char *scope, int64_t deadline_ms)
{
    struct dirent **entries;
    const char *variant = strcmp(scope, "root") ? scope : "";
    const char *separator = *variant ? "-" : "";
    unsigned cases = 0;
    unsigned timed_out = 0;
    unsigned skipped = 0;
    int expired = 0;
    int environment_failed = 0;
    struct stat scratch;
    int flags = CLONE_NEWNS | CLONE_NEWNET | CLONE_NEWIPC | CLONE_NEWUTS;

    if (stat("/tmp", &scratch) < 0) {
        perror("CSCC: find LTP scratch filesystem");
        return 125;
    }
    if (select_ltp_shell() < 0) {
        perror("CSCC: prepare LTP shell");
        return 125;
    }
    int count = scandir(LTP_BIN, &entries, ltp_entry, alphasort);
    if (count < 0) {
        perror("CSCC: enumerate LTP cases");
        return 125;
    }

    if (setenv("LTPROOT", "/ltp", 1) < 0 ||
        setenv("LTP_COLORIZE_OUTPUT", "0", 1) < 0 ||
        setenv("TMPDIR", "/tmp", 1) < 0 ||
        setenv("PATH", "/bin:/sbin:/usr/bin:/usr/sbin:" LTP_BIN, 1) < 0) {
        perror("CSCC: set LTP environment");
        for (int i = 0; i < count; ++i)
            free(entries[i]);
        free(entries);
        return 125;
    }

    int cgroup_root = open_ltp_cgroups();
    if (cgroup_root < 0 && errno != ENODEV) {
        perror("CSCC: open LTP cgroup hierarchy");
        environment_failed = 1;
    }

    /*
     * This follows the pre-20250615 LTP script's traversal and serial format.
     * Every program gets a hard deadline and a private process tree so one
     * stuck program cannot block the remaining cases or leave daemons behind.
     */
    printf("#### OS COMP TEST GROUP START ltp%s%s ####\n", separator, variant);
    for (int i = 0; i < count; ++i) {
        char path[sizeof(LTP_BIN) + sizeof(entries[i]->d_name) + 1];
        const char *name = entries[i]->d_name;
        struct stat st;
        /* Leave room for namespace teardown and the official end marker. */
        int64_t remaining = deadline_ms - monotonic_ms() - 1000;

        if (remaining <= 0) {
            expired = 1;
            free(entries[i]);
            continue;
        }

        snprintf(path, sizeof(path), "%s/%s", LTP_BIN, name);
        if (stat(path, &st) == 0 && S_ISREG(st.st_mode)) {
            /* These stress cases require a disposable VM of their own. */
            if (!strcmp(name, "crash01") || !strcmp(name, "crash02")) {
                printf("SKIP LTP CASE %s : whole-VM crash stress\n", name);
                ++skipped;
                free(entries[i]);
                continue;
            }
            printf("RUN LTP CASE %s\n", name);
            int case_timeout = remaining < 30000 ? (int)remaining : 30000;
            int status = run_with_scratch(path, scratch.st_dev, flags, case_timeout,
                                          &environment_failed);
            if (cgroup_root >= 0 && release_ltp_cgroups(cgroup_root) < 0) {
                perror("CSCC: remove LTP cgroups");
                environment_failed = 1;
            }

            /* A case can end after printing a prompt without a newline. */
            printf("\nFAIL LTP CASE %s : %d\n", name, status);
            ++cases;
            if (status == 124)
                ++timed_out;
        }
        free(entries[i]);
    }
    free(entries);
    if (cgroup_root >= 0)
        close(cgroup_root);
    printf("CSCC: LTP cases=%u timed_out=%u skipped=%u\n", cases, timed_out, skipped);
    if (expired)
        puts("CSCC: LTP group deadline reached");
    printf("#### OS COMP TEST GROUP END ltp%s%s ####\n", separator, variant);
    if (expired)
        return 124;
    return !environment_failed && (cases || skipped) ? 0 : 125;
}
