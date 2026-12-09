// SPDX-License-Identifier: GPL-2.0-only
#ifndef CSCC_SUPERVISE_H
#define CSCC_SUPERVISE_H

#include <stdint.h>
#include <sys/types.h>

int64_t monotonic_ms(void);
int wait_status(pid_t child);
int run_isolated(int (*job)(void *), void *arg, int namespaces, int timeout_ms);

#endif
