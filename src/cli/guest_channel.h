// SPDX-License-Identifier: GPL-2.0-only
// Running a command in a VM, over a connection to the agent inside it.
#pragma once

#include <stdbool.h>
#include <stddef.h>

struct guest_command {
	char **arguments;           // ends with NULL
	char **variables;           // the environment, as NAME=VALUE; ends with NULL
	const char *directory;      // NULL: wherever the agent is
	double deadline;            // from deadline_after(), 0 for none
	bool in_terminal;           // the command gets a terminal, and ours is taken over for it
	void (*when_started)(void); // may be NULL
	int input;                  // -1: the command gets no input
	int output, errors;
};

// The moment that is this many seconds from now. 0 stays 0: no deadline.
double deadline_after(double seconds);

// Runs the command until it ends. Returns its exit status, EXIT_TIME_LIMIT, or EXIT_FVM_FAILED if
// the VM is gone.
int run_in_guest(int channel, const struct guest_command *command);

// Writes everything, also to a non-blocking file descriptor. Fails with ETIMEDOUT if that is not
// possible before the deadline, because nobody reads what we write. A deadline of 0 means none.
bool write_all(int fd, const void *data, size_t length, double deadline);
