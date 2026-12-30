// SPDX-License-Identifier: GPL-2.0-only
// Opens connections to servers on the internet for a VM that has no network, if they are allowed.
#pragma once

#include <stdbool.h>
#include <sys/types.h>

#include "allowlist.h"

struct gatekeeper {
	pid_t pid;
	int ready; // a pipe, for wait_for_gatekeeper()
};

// Starts a process for this, which ends with the VM. socket_file is the socket on which the VM
// accepts direct connections, opened with O_PATH. What is blocked gets written to log.
struct gatekeeper start_gatekeeper(const struct allowlist *list, int socket_file, int log);

// Until programs in the VM can connect. Returns false if that did not work.
bool wait_for_gatekeeper(const struct gatekeeper *gatekeeper);

// Tells the user what was blocked since the log had this length, and how to allow it: in the setup
// of this name, or if that is NULL, with an option.
void show_blocked(int log, off_t since, const char *setup);
