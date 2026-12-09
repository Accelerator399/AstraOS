// SPDX-License-Identifier: GPL-2.0-only
#include <stdio.h>
#include <sys/mount.h>
#include <sys/utsname.h>

#include "runtime.h"
#include "suite.h"

int main(void)
{
    struct utsname machine;

    setvbuf(stdout, NULL, _IOLBF, 0);
    if (uname(&machine) == 0)
        printf("CSCC: Linux %s on %s\n", machine.release, machine.machine);
    if (mount_system() == 0 && mount_suite() == 0) {
        if (setup_basic_volume() < 0)
            perror("CSCC: attach auxiliary FAT volume");
        run_suites();
        if (umount(SUITE_MOUNT) < 0)
            perror("CSCC: unmount test disk");
    }
    poweroff();
}
