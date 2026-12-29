// SPDX-License-Identifier: GPL-2.0-only
// Starting a program with a pipe, and waiting for it.
#define _GNU_SOURCE
#include "host_program.h"

#include <errno.h>
#include <fcntl.h>
#include <spawn.h>
#include <stdbool.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "fvm.h"

struct host_program start_host_program(char **arguments, int stream)
{
	int ends[2]; // for reading, for writing
	if (pipe2(ends, O_CLOEXEC))
		die("cannot make a pipe: %s", strerror(errno));
	int theirs = stream == STDIN_FILENO ? ends[0] : ends[1];
	struct host_program program = {.pipe = stream == STDIN_FILENO ? ends[1] : ends[0]};

	posix_spawn_file_actions_t actions;
	posix_spawn_file_actions_init(&actions);
	posix_spawn_file_actions_adddup2(&actions, theirs, stream);
	int error = posix_spawnp(&program.pid, arguments[0], &actions, NULL, arguments, environ);
	if (error)
		die("cannot run %s on this machine: %s", arguments[0], strerror(error));
	posix_spawn_file_actions_destroy(&actions);
	close(theirs);
	return program;
}

int finish_host_program(struct host_program program, int guest_status)
{
	int wait_status;
	close(program.pipe);
	bool succeeded = waitpid(program.pid, &wait_status, 0) == program.pid &&
			 WIFEXITED(wait_status) && WEXITSTATUS(wait_status) == 0;
	if (guest_status)
		return guest_status;
	return succeeded ? 0 : EXIT_FVM_FAILED;
}
