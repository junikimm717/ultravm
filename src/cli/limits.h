// SPDX-License-Identifier: GPL-2.0-only
// How much all VMs of this user may take together, as set with "fvm limits".
#pragma once

#include <stdbool.h>
#include <stddef.h>

// 0: no limit
struct limits {
	long vms;
	long memory_mib; // what the VMs may use at most, not what they are using
};

// Writes the path of a file next to the one with the limits. That directory depends on nothing but
// the user, so that everybody whose VMs have to be counted together finds the same one.
void limits_directory_file(char *path, size_t size, const char *name);

// Returns whether there are any limits.
bool load_limits(struct limits *limits);

// Changes those that are named in the arguments, like "vms=20" or "memory=none".
void change_limits(char **arguments);
