// SPDX-License-Identifier: GPL-2.0-only
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "suite.h"

static int directory(const char *name, mode_t mode)
{
    struct stat st;

    if (mkdir(name, mode) == 0)
        return 0;
    if (errno == EEXIST && lstat(name, &st) == 0 && S_ISDIR(st.st_mode))
        return 0;
    return -1;
}

static int link_missing(const char *target, const char *name)
{
    if (symlink(target, name) == 0 || errno == EEXIST)
        return 0;
    return -1;
}

static int mount_test_fs(void)
{
    if (directory("/dev", 0755) < 0 ||
        directory("/proc", 0755) < 0 ||
        directory("/sys", 0755) < 0 ||
        mount("devtmpfs", "/dev", "devtmpfs", 0, NULL) < 0 ||
        mount("proc", "/proc", "proc", 0, NULL) < 0 ||
        mount("sysfs", "/sys", "sysfs", 0, NULL) < 0 ||
        directory("/dev/pts", 0755) < 0 ||
        mount("devpts", "/dev/pts", "devpts", 0, "newinstance,ptmxmode=0666,mode=0620") < 0)
        return -1;
    return 0;
}

static int install_busybox(void)
{
    pid_t child;
    int status;

    if (access("/bin/sh", X_OK) == 0)
        return 0;
    child = fork();
    if (child < 0)
        return -1;
    if (child == 0) {
        execl("/busybox", "busybox", "--install", "-s", "/bin", (char *)NULL);
        _exit(127);
    }
    while (waitpid(child, &status, 0) < 0) {
        if (errno != EINTR)
            return -1;
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        errno = ENOEXEC;
        return -1;
    }
    return access("/bin/sh", X_OK);
}

static int write_missing(const char *path, const char *contents)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
    size_t left = strlen(contents);

    if (fd < 0)
        return errno == EEXIST ? 0 : -1;
    while (left) {
        ssize_t n = write(fd, contents, left);

        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0) {
            int error = n < 0 ? errno : EIO;

            close(fd);
            unlink(path);
            errno = error;
            return -1;
        }
        left -= (size_t)n;
        contents += n;
    }
    return close(fd);
}

static int setup_files(void)
{
    umask(0);
    if (directory("/bin", 0755) < 0 || directory("/etc", 0755) < 0 ||
        directory("/root", 0700) < 0 || directory("/run", 0755) < 0 ||
        directory("/tmp", 01777) < 0 || directory("/var", 0755) < 0 ||
        directory("/var/tmp", 01777) < 0 || link_missing("lib", "/lib64") < 0 ||
        link_missing("/proc/self/mounts", "/etc/mtab") < 0 ||
        write_missing("/etc/passwd",
                      "root:x:0:0:root:/root:/bin/sh\n"
                      "bin:x:1:1:bin:/bin:/bin/sh\n"
                      "daemon:x:2:2:daemon:/:/bin/sh\n"
                      "nobody:x:65534:65534:nobody:/:/bin/sh\n") < 0 ||
        write_missing("/etc/group",
                      "root:x:0:\nbin:x:1:\ndaemon:x:2:\nnogroup:x:65534:\n") < 0 ||
        write_missing("/etc/hosts", "127.0.0.1 localhost cscc\n::1 localhost\n") < 0 ||
        write_missing("/etc/nsswitch.conf", "passwd: files\ngroup: files\nhosts: files dns\n") < 0)
        return -1;
    umask(0022);
    return 0;
}

static int setup_libc(void)
{
    /* The release image ships musl as libc.so and omits its PT_INTERP names. */
    if (access("/lib/libc.so.6", F_OK) == 0 || access("/lib/libc.so", F_OK) != 0)
        return 0;
#if defined(__loongarch__)
    return link_missing("libc.so", "/lib/ld-musl-loongarch-lp64d.so.1");
#elif defined(__riscv)
    if (link_missing("libc.so", "/lib/ld-musl-riscv64-sf.so.1") < 0)
        return -1;
    return link_missing("libc.so", "/lib/ld-musl-riscv64.so.1");
#else
#error Unsupported contest architecture
#endif
}

static int enable_loopback(void)
{
    struct ifreq lo = { .ifr_name = "lo" };
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    int result = -1;

    if (fd < 0)
        return -1;
    if (ioctl(fd, SIOCGIFFLAGS, &lo) == 0) {
        lo.ifr_flags |= IFF_UP;
        result = ioctl(fd, SIOCSIFFLAGS, &lo);
    }
    close(fd);
    return result;
}

int setup_test_root(const char *root)
{
    if (chdir(root) < 0 || chroot(".") < 0 || chdir("/") < 0 ||
        mount_test_fs() < 0 || setup_files() < 0 || setup_libc() < 0 ||
        install_busybox() < 0 || sethostname("cscc", 4) < 0 ||
        enable_loopback() < 0)
        return -1;

    if (clearenv() != 0 ||
        setenv("PATH", "/bin:/sbin:/usr/bin:/usr/sbin", 1) < 0 ||
        setenv("LD_LIBRARY_PATH", "/lib:/lib64", 1) < 0 ||
        setenv("HOME", "/root", 1) < 0 || setenv("USER", "root", 1) < 0 ||
        setenv("LANG", "C", 1) < 0 || setenv("TZ", "UTC0", 1) < 0 ||
        setenv("TERM", "vt100", 1) < 0)
        return -1;
    return 0;
}
