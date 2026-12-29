// SPDX-License-Identifier: GPL-2.0-only
// Starting commands, with pipes or in a terminal.
#pragma once

#include "terminal.h"

struct command {
	char **arguments, **variables; // both end with a null pointer
	const char *directory;         // or null: stay here
	struct terminal terminal;      // used instead of pipes if it is there
};

struct process {
	int pid;
	int exit_fd; // becomes readable when the process has ended
	// Our ends of its pipes, -1 once closed. All of them are non-blocking.
	int input, output, errors;
};

// If this fails, pid is negative. The caller has to close terminal.theirs afterwards: once the
// command has closed it as well, we learn that nothing will follow.
struct process start_process(const struct command *command);

// From what waitpid() says to what shells say: 128 + N after signal N.
int exit_code(int wait_status);

// Writing to a command that no longer reads then fails, instead of ending us. Commands start
// without this.
void survive_broken_pipes(void);

// Whether Linux may pick this process when it needs memory. Commands always start with yes.
void allow_killing_for_memory(int allow);

// Then processes that we start disappear by themselves when they end.
void forget_children(void);
void remember_children(void); // the opposite, also for the commands that we start

void close_fd(int *fd);
int set_fd(int fd, int operation, long argument);
