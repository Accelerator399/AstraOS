// SPDX-License-Identifier: GPL-2.0-only
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <fcntl.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "runtime.h"
#include "suite.h"

static int register_interpreter(const char *rule)
{
    size_t length = strlen(rule);
    int fd = open("/proc/sys/fs/binfmt_misc/register", O_WRONLY | O_CLOEXEC);

    if (fd < 0)
        return -1;
    ssize_t written = write(fd, rule, length);
    int error = written < 0 ? errno : EIO;

    close(fd);
    if (written == (ssize_t)length)
        return 0;
    errno = error;
    return -1;
}

static int register_shell_fallback(void)
{
    if (mount("binfmt_misc", "/proc/sys/fs/binfmt_misc", "binfmt_misc", 0, NULL) < 0 ||
        register_interpreter(":cscc-shell:E::sh::/bin/sh:\n") < 0 ||
        register_interpreter(":cscc-lmbench:M::/code/lmbench_src/::/bin/sh:\n") < 0)
        return -1;
    return 0;
}

int mount_system(void)
{
    if (mount("devtmpfs", "/dev", "devtmpfs", 0, NULL) < 0 ||
        mount("proc", "/proc", "proc", 0, NULL) < 0 ||
        mount("sysfs", "/sys", "sysfs", 0, NULL) < 0 ||
        mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) < 0) {
        perror("CSCC: mount system filesystems");
        return -1;
    }
    if (register_shell_fallback() < 0) {
        perror("CSCC: register shell interpreters");
        return -1;
    }
    return 0;
}

static int is_virtio_disk(const char *name)
{
    const unsigned char *suffix = (const unsigned char *)name + 2;

    if (strncmp(name, "vd", 2) || !*suffix)
        return 0;
    while (*suffix && islower(*suffix))
        ++suffix;
    return !*suffix;
}

static int has_suite(const char *root)
{
    struct dirent *entry;
    DIR *dir = opendir(root);

    if (!dir)
        return 0;
    while ((entry = readdir(dir))) {
        if (is_test_script(entry->d_name)) {
            closedir(dir);
            return 1;
        }
    }
    closedir(dir);
    return 0;
}

int mount_suite(void)
{
    const struct timespec delay = { .tv_nsec = 100000000 };
    /* Allow device registration to finish before reporting a missing disk. */
    for (int attempt = 0; attempt < 50; ++attempt) {
        struct dirent **disks;
        int count = scandir("/dev", &disks, NULL, versionsort);
        int mounted = 0;

        if (count < 0) {
            perror("CSCC: scan /dev");
            return -1;
        }
        for (int i = 0; i < count; ++i) {
            char path[sizeof(disks[i]->d_name) + sizeof("/dev/")];
            struct stat st;
            const char *name = disks[i]->d_name;

            if (mounted || !is_virtio_disk(name))
                continue;
            snprintf(path, sizeof(path), "/dev/%s", name);
            if (stat(path, &st) < 0 || !S_ISBLK(st.st_mode) ||
                mount(path, SUITE_MOUNT, "ext4", 0, NULL) < 0)
                continue;
            if (has_suite(SUITE_MOUNT) || has_suite(SUITE_MOUNT "/musl") ||
                has_suite(SUITE_MOUNT "/glibc")) {
                printf("CSCC: mounted %s as ext4\n", path);
                mounted = 1;
            } else if (umount(SUITE_MOUNT) < 0) {
                perror("CSCC: unmount unrecognized disk");
                mounted = -1;
            }
        }
        for (int i = 0; i < count; ++i)
            free(disks[i]);
        free(disks);
        if (mounted)
            return mounted > 0 ? 0 : -1;
        nanosleep(&delay, NULL);
    }
    fputs("CSCC: no virtio EXT4 disk with test scripts\n", stderr);
    return -1;
}

void poweroff(void)
{
    sync();
    puts("CSCC: poweroff");
    if (reboot(RB_POWER_OFF) < 0)
        perror("CSCC: poweroff");
    for (;;)
        pause();
}
