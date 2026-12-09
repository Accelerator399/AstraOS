// SPDX-License-Identifier: GPL-2.0-only
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/magic.h>
#include <net/if.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <unistd.h>

static void check_program_break(void)
{
    long current = syscall(SYS_brk, 0);
    long grown = current + 64;

    assert(current > 0 && syscall(SYS_brk, grown) == grown);
    volatile unsigned char *last = (void *)(uintptr_t)(grown - 1);
    *last = 0x5a;
    assert(*last == 0x5a);
    assert(syscall(SYS_brk, current) == current);
}

static void check_process(void)
{
    char text[7] = { 0 };
    int ends[2], status;

    assert(pipe(ends) == 0);
    pid_t child = fork();
    assert(child >= 0);
    if (child == 0) {
        close(ends[0]);
        assert(dup2(ends[1], STDOUT_FILENO) == STDOUT_FILENO);
        close(ends[1]);
        execl("/probe", "probe", "child", (char *)NULL);
        perror("execl /probe");
        _exit(99);
    }

    close(ends[1]);
    assert(read(ends[0], text, sizeof(text)) == 6);
    assert(!strcmp(text, "child\n"));
    assert(waitpid(child, &status, 0) == child);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 17);
    close(ends[0]);
}

static void check_storage(void)
{
    const char content[] = "shared ext4 page";
    struct statfs fs;
    int fd;

    assert(statfs("/", &fs) == 0 && (unsigned long)fs.f_type == EXT4_SUPER_MAGIC);
    fd = open("/tmp/cscc-probe", O_CREAT | O_EXCL | O_RDWR, 0600);
    assert(fd >= 0);
    assert(write(fd, content, sizeof(content)) == sizeof(content));
    void *page = mmap(NULL, sizeof(content), PROT_READ, MAP_SHARED, fd, 0);
    assert(page != MAP_FAILED && !memcmp(page, content, sizeof(content)));
    assert(munmap(page, sizeof(content)) == 0);
    close(fd);
    assert(unlink("/tmp/cscc-probe") == 0);
    assert(mount("/dev/vda2", "/aux", "vfat", 0, NULL) == 0);
    assert(statfs("/aux", &fs) == 0 && (unsigned long)fs.f_type == MSDOS_SUPER_MAGIC);
    assert(umount("/aux") == 0);
}

static void check_loopback(void)
{
    struct ifreq lo = { .ifr_name = "lo" };
    int fd = socket(AF_INET, SOCK_DGRAM, 0);

    assert(fd >= 0);
    assert(ioctl(fd, SIOCGIFFLAGS, &lo) == 0);
    assert(lo.ifr_flags & IFF_UP);
    close(fd);
}

int main(int argc, char **argv)
{
    struct utsname system;

    if (argc == 2 && !strcmp(argv[1], "child")) {
        check_program_break();
        puts("child");
        return 17;
    }
    assert(getpid() > 1 && getppid() > 0);
    assert(uname(&system) == 0);
    check_process();
    check_storage();
    check_loopback();
    printf("PROBE: syscall, ELF, namespaces, EXT4 and FAT passed on %s\n", system.machine);
    return 0;
}
