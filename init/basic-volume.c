// SPDX-License-Identifier: GPL-2.0-only
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/loop.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "runtime.h"

int setup_basic_volume(void)
{
    struct stat st;
    char path[32];
    int number, control, image, loop;

    if (lstat("/dev/vda2", &st) == 0)
        return 0;
    if (errno != ENOENT)
        return -1;

    control = open("/dev/loop-control", O_RDWR | O_CLOEXEC);
    if (control < 0)
        return -1;
    number = ioctl(control, LOOP_CTL_GET_FREE);
    close(control);
    if (number < 0)
        return -1;

    snprintf(path, sizeof(path), "/dev/loop%d", number);
    image = open("/basic-fat.img", O_RDWR | O_CLOEXEC);
    if (image < 0)
        return -1;
    loop = open(path, O_RDWR | O_CLOEXEC);
    if (loop < 0) {
        close(image);
        return -1;
    }

    int result = ioctl(loop, LOOP_SET_FD, image);
    if (result == 0) {
        result = symlink(path, "/dev/vda2");
        if (result < 0) {
            int error = errno;

            ioctl(loop, LOOP_CLR_FD, 0);
            errno = error;
        }
    }
    close(loop);
    close(image);
    return result;
}
