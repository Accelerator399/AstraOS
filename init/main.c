// SPDX-License-Identifier: GPL-2.0-only
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/reboot.h>
#include <unistd.h>

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    puts("CSCC: init started");
    sync();
    puts("CSCC: poweroff");
    if (reboot(RB_POWER_OFF) < 0)
        perror("CSCC: poweroff");
    for (;;)
        pause();
}
