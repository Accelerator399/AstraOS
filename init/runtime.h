// SPDX-License-Identifier: GPL-2.0-only
#ifndef CSCC_RUNTIME_H
#define CSCC_RUNTIME_H

#define SUITE_MOUNT "/suite"

int mount_system(void);
int mount_suite(void);
int setup_basic_volume(void);
void poweroff(void) __attribute__((noreturn));

#endif
