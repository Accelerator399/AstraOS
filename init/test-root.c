// SPDX-License-Identifier: GPL-2.0-only
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/sendfile.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include "runtime.h"
#include "suite.h"
#include "supervise.h"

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
        mount("devpts", "/dev/pts", "devpts", 0, "newinstance,ptmxmode=0666,mode=0620") < 0 ||
        directory("/dev/shm", 01777) < 0 ||
        mount("tmpfs", "/dev/shm", "tmpfs", MS_NODEV | MS_NOSUID, "mode=1777") < 0 ||
        directory("/dev/mqueue", 0755) < 0 ||
        mount("mqueue", "/dev/mqueue", "mqueue", 0, NULL) < 0)
        return -1;
    return 0;
}

static int install_busybox(void)
{
    pid_t child;

    if (access("/bin/sh", X_OK) == 0)
        return 0;
    child = fork();
    if (child < 0)
        return -1;
    if (child == 0) {
        execl("/busybox", "busybox", "--install", "-s", "/bin", (char *)NULL);
        _exit(127);
    }
    if (wait_status(child) != 0) {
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
        link_missing("/busybox", "/bin/busybox") < 0 ||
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

static int install_runtime_file(int input, const char *target)
{
    char staging[] = "/tmp/.cscc-file-XXXXXX";
    struct stat st;
    int output, result = -1;

    if (access(target, F_OK) == 0)
        return 0;
    if (fstat(input, &st) < 0)
        return -1;
    if (!S_ISREG(st.st_mode) || st.st_size == 0) {
        errno = EINVAL;
        return -1;
    }
    output = mkstemp(staging);
    if (output < 0)
        return -1;
    off_t offset = 0;
    while (offset < st.st_size) {
        ssize_t n = sendfile(output, input, &offset, (size_t)(st.st_size - offset));

        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0) {
            if (n == 0)
                errno = EIO;
            break;
        }
    }
    if (offset == st.st_size && fchmod(output, st.st_mode & 0777) == 0 &&
        (link(staging, target) == 0 || errno == EEXIST))
        result = 0;

    int error = errno;
    close(output);
    unlink(staging);
    errno = error;
    return result;
}

static int copy_runtime_library(int lib_dir, const char *name)
{
    char target[128];
    int input = openat(lib_dir, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);

    if (input < 0)
        return errno == ENOENT ? 0 : -1;
    snprintf(target, sizeof(target), "/lib/%s", name);
    int result = install_runtime_file(input, target);
    close(input);
    return result;
}

static int setup_libc(int glibc_dir, int gcc_runtime)
{
#if defined(__loongarch__)
    const char *musl_loader = "ld-musl-loongarch-lp64d.so.1";
    const char *glibc_loader = "ld-linux-loongarch-lp64d.so.1";
#elif defined(__riscv)
    const char *musl_loader = "ld-musl-riscv64-sf.so.1";
    const char *glibc_loader = "ld-linux-riscv64-lp64d.so.1";
#else
#error Unsupported contest architecture
#endif
    char path[128];

    /*
     * The release's musl tree carries libc.so and also includes basic ELFs
     * built with glibc. Keep both interpreters at their original paths.
     */
    if (access("/lib/libc.so", F_OK) == 0 &&
        (glibc_dir >= 0 || access("/lib/libc.so.6", F_OK) != 0)) {
        snprintf(path, sizeof(path), "/lib/%s", musl_loader);
        if (link_missing("libc.so", path) < 0)
            return -1;
#if defined(__riscv)
        if (link_missing("libc.so", "/lib/ld-musl-riscv64.so.1") < 0)
            return -1;
#endif
    }
    if (glibc_dir >= 0 &&
        (copy_runtime_library(glibc_dir, glibc_loader) < 0 ||
         copy_runtime_library(glibc_dir, "libc.so.6") < 0 ||
         copy_runtime_library(glibc_dir, "libm.so.6") < 0))
        return -1;
    if (gcc_runtime >= 0 && access("/lib/libc.so.6", F_OK) == 0 &&
        access("/lib64/libgcc_s.so.1", F_OK) != 0 &&
        access("/usr/lib/libgcc_s.so.1", F_OK) != 0 &&
        access("/usr/lib64/libgcc_s.so.1", F_OK) != 0 &&
        install_runtime_file(gcc_runtime, "/lib/libgcc_s.so.1") < 0)
        return -1;
    return 0;
}

int enable_loopback(void)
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

int setup_ipv4_service_address(void)
{
    struct ifreq request = { .ifr_name = "lo:cscc" };
    struct sockaddr_in address = { .sin_family = AF_INET };
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);

    if (fd < 0)
        return -1;
    /*
     * getaddrinfo(AI_ADDRCONFIG) in glibc ignores 127.0.0.1 when looking
     * for a configured IPv4 address. Assign a local documentation address
     * inside this private namespace, without changing the benchmark peer.
     */
    address.sin_addr.s_addr = htonl(0xc0000201);
    memcpy(&request.ifr_addr, &address, sizeof(address));
    int result = ioctl(fd, SIOCSIFADDR, &request);

    if (result == 0) {
        address.sin_addr.s_addr = htonl(0xffffffff);
        memcpy(&request.ifr_netmask, &address, sizeof(address));
        result = ioctl(fd, SIOCSIFNETMASK, &request);
    }
    close(fd);
    return result;
}

int setup_test_root(const char *root, const char *group)
{
    int glibc_dir = -1;
    int gcc_runtime = -1;
    int scheduler_compat = -1;
    int unixbench_data = -1;
    int preload = 0;
    int error;

#if defined(__loongarch__)
    scheduler_compat = open("/libcscc-scheduler.so", O_RDONLY | O_CLOEXEC);
    if (scheduler_compat < 0)
        return -1;

#endif
    if (!strcmp(group, "unixbench_testcode.sh")) {
        unixbench_data = open("/unixbench-sort.src", O_RDONLY | O_CLOEXEC);
        if (unixbench_data < 0) {
            if (scheduler_compat >= 0)
                close(scheduler_compat);
            return -1;
        }
    }
    if (!strcmp(root, SUITE_MOUNT "/musl"))
        glibc_dir = open(SUITE_MOUNT "/glibc/lib", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    else
        gcc_runtime = open("/libgcc_s.so.1", O_RDONLY | O_CLOEXEC);
    error = chdir(root) < 0 || chroot(".") < 0 || chdir("/") < 0 ||
            mount_test_fs() < 0 || setup_files() < 0;
    if (unixbench_data >= 0) {
        if (!error)
            error = install_runtime_file(unixbench_data, "/sort.src") < 0;
        close(unixbench_data);
    }
    if (!error && scheduler_compat >= 0 && access("/lib/libc.so", F_OK) == 0 &&
        (glibc_dir >= 0 || access("/lib/libc.so.6", F_OK) != 0)) {
        preload = 1;
        error = install_runtime_file(scheduler_compat, "/lib/libcscc-scheduler.so") < 0;
    }
    if (scheduler_compat >= 0)
        close(scheduler_compat);
    if (!error)
        error = setup_libc(glibc_dir, gcc_runtime) < 0;
    if (gcc_runtime >= 0)
        close(gcc_runtime);
    if (glibc_dir >= 0)
        close(glibc_dir);
    if (error || install_busybox() < 0 || sethostname("cscc", 4) < 0 ||
        enable_loopback() < 0)
        return -1;

    if (clearenv() != 0 ||
        setenv("PATH", "/bin:/sbin:/usr/bin:/usr/sbin", 1) < 0 ||
        setenv("LD_LIBRARY_PATH", "/lib:/lib64", 1) < 0 ||
        setenv("HOME", "/root", 1) < 0 || setenv("USER", "root", 1) < 0 ||
        setenv("LANG", "C", 1) < 0 || setenv("TZ", "UTC0", 1) < 0 ||
        setenv("TERM", "vt100", 1) < 0)
        return -1;
    if (preload && setenv("LD_PRELOAD", "/lib/libcscc-scheduler.so", 1) < 0)
        return -1;
    return 0;
}

static int lmbench_calibrate(const char *command, const char *variable)
{
    char value[72], *end;
    FILE *stream = popen(command, "r");
    int read_value;
    double parsed;

    if (!stream)
        return -1;
    read_value = fgets(value, sizeof(value), stream) != NULL;
    if (pclose(stream) != 0 || !read_value)
        return -1;

    value[strcspn(value, "\n")] = '\0';
    parsed = strtod(value, &end);
    if (end == value || *end || !isfinite(parsed) || parsed < 0)
        return -1;
    if (setenv(variable, value, 1) < 0)
        return -1;
    printf("CSCC: lmbench %s=%s\n", variable, value);
    return 0;
}

int setup_lmbench(void)
{
    if (access("/lmbench_all", X_OK) != 0)
        return 0;

    /* The official executables' helper scripts embed the build directory. */
    if (directory("/code", 0755) < 0 || directory("/code/lmbench_src", 0755) < 0 ||
        directory("/code/lmbench_src/bin", 0755) < 0 ||
        directory("/code/lmbench_src/bin/build", 0755) < 0 ||
        link_missing("/lmbench_all", "/code/lmbench_src/bin/build/lmbench_all") < 0)
        return -1;

    /* Reuse measurements from the benchmark's own calibration programs. */
    if (lmbench_calibrate("./lmbench_all enough", "ENOUGH") < 0 ||
        lmbench_calibrate("./lmbench_all timing_o", "TIMING_O") < 0 ||
        lmbench_calibrate("./lmbench_all loop_o", "LOOP_O") < 0)
        fputs("CSCC: lmbench will calibrate remaining constants internally\n", stderr);
    return 0;
}
