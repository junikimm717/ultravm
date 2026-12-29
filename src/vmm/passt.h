// SPDX-License-Identifier: GPL-2.0-only
// Starts passt, a program that gives a VM network access without needing any privileges (-n user).
#pragma once
#include <stdbool.h>

#define MAX_FORWARDS 16

struct passt_options {
	const char *forwards[MAX_FORWARDS]; // [ADDRESS/]HOST_PORT:GUEST_PORT
	int forward_count;
	bool allow_host_loopback;
	bool allow_lan;
	bool dns;
};

// Also enables the egress filter, unless the local network is allowed. Returns the socket.
int passt_start(const struct passt_options *options);
