// SPDX-License-Identifier: GPL-2.0-only
#ifndef CSCC_SUITE_H
#define CSCC_SUITE_H

#include <stdint.h>

int is_test_script(const char *name);
int setup_test_root(const char *root, const char *group);
int run_suites(void);
int setup_lmbench(void);
int run_ltp(const char *scope, int64_t deadline_ms);
int enable_loopback(void);
int setup_ipv4_service_address(void);

#endif
