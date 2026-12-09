// SPDX-License-Identifier: GPL-2.0-only
#ifndef CSCC_SUITE_H
#define CSCC_SUITE_H

int is_test_script(const char *name);
int setup_test_root(const char *root);
int run_suites(void);
int setup_lmbench(void);
int run_ltp(const char *scope);
int enable_loopback(void);
int setup_ipv4_service_address(void);

#endif
