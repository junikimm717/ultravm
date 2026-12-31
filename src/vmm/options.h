// SPDX-License-Identifier: GPL-2.0-only
// The command line of fastvm.
#pragma once
#include "sandbox.h"
#include "snapshot_start.h"
#include "virtio.h"
#include "vm.h"

#include <stdbool.h>
#include <stddef.h>

struct options {
	const char *kernel;
	const char *initrd;
	const char *command_line;
	size_t memory_mib;
	int vcpu_count;
	char *disks[MAX_DEVICES];
	int disk_count;
	char *network;
	const char *channel;
	const char *direct;
	const char *fork_socket;
	int held_fds[MAX_HELD_FDS];
	int held_count;
	const char *snapshot_to_save;
	const char *snapshot_to_restore;
	char *older_layers[MAX_LAYERS]; // that this snapshot is based on, the oldest first
	int older_layer_count;
	int training_ms;
	int first_host_cpu; // -1: do not pin
	size_t disk_write_budget_mib;
	size_t disk_growth_limit_mib;
	enum sandbox_mode sandbox;
	bool verbose;
	int profile_interval_us;
	const char *profile_path;
};

// Exits with status 2 if something is wrong.
struct options parse_command_line(int argc, char **argv);
