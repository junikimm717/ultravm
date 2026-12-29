// SPDX-License-Identifier: GPL-2.0-only
// Programs on this computer that exchange data with a command in the VM.
#pragma once

#include <sys/types.h>

struct host_program {
	pid_t pid;
	int pipe; // our end of the pipe
};

// The program is found in PATH, unless it has a slash. `stream` is what it has at its end of the
// pipe: STDIN_FILENO or STDOUT_FILENO.
struct host_program start_host_program(char **arguments, int stream);

// Closes the pipe and waits for the program. Returns the exit status for both sides together.
int finish_host_program(struct host_program program, int guest_status);
