// SPDX-License-Identifier: GPL-2.0-only
// Builds the list of system calls that this process may still make while the guest runs.
#pragma once
#include <linux/filter.h>

#define MAX_FILTER_LENGTH 256

struct syscall_filter {
	struct sock_filter instructions[MAX_FILTER_LENGTH];
	int length;
};

// The list depends on the devices and options. Any other system call kills the process.
void build_syscall_filter(struct syscall_filter *filter);
