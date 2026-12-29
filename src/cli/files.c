// SPDX-License-Identifier: GPL-2.0-only
// Copies directories into and out of a VM: one tar here, another in the VM, and a pipe between.
#define _GNU_SOURCE
#include "files.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "fvm.h"

struct host_tar {
	pid_t pid;
	int pipe; // our end of the pipe to or from it
};

// stream is what tar has at its end of the pipe: STDIN_FILENO or STDOUT_FILENO.
static struct host_tar start_host_tar(char **arguments, int stream)
{
	int ends[2]; // for reading, for writing
	if (pipe2(ends, O_CLOEXEC))
		die("cannot make a pipe: %s", strerror(errno));
	int theirs = stream == STDIN_FILENO ? ends[0] : ends[1];
	struct host_tar tar = {.pipe = stream == STDIN_FILENO ? ends[1] : ends[0]};

	posix_spawn_file_actions_t actions;
	posix_spawn_file_actions_init(&actions);
	posix_spawn_file_actions_adddup2(&actions, theirs, stream);
	int error = posix_spawnp(&tar.pid, "tar", &actions, NULL, arguments, environ);
	if (error)
		die("cannot run tar on this machine: %s", strerror(error));
	posix_spawn_file_actions_destroy(&actions);
	close(theirs);
	return tar;
}

// Returns the exit status of the whole copy.
static int finish(struct host_tar tar, int guest_status)
{
	int wait_status;
	close(tar.pipe);
	bool succeeded = waitpid(tar.pid, &wait_status, 0) == tar.pid && WIFEXITED(wait_status) &&
			 WEXITSTATUS(wait_status) == 0;
	if (guest_status)
		return guest_status;
	return succeeded ? 0 : EXIT_FVM_FAILED;
}

int push_directory(int channel, const struct guest_command *settings, const char *host_directory,
		   const char *guest_directory)
{
	// Images of the project are big, and useless in a VM
	char *pack[] = {"tar", "-C", (char *)host_directory, "--exclude=./.fvm", "-cf", "-",
			".",   NULL};
	char *unpack[] = {
	    "sh",
	    "-c",
	    "mkdir -p \"$1\" && exec tar -C \"$1\" --no-same-owner -xf -",
	    "sh",
	    (char *)guest_directory,
	    NULL,
	};
	struct host_tar tar = start_host_tar(pack, STDOUT_FILENO);
	struct guest_command command = {
	    .arguments = unpack,
	    .variables = settings->variables,
	    .deadline = settings->deadline,
	    .when_started = settings->when_started,
	    .input = tar.pipe,
	    .output = STDERR_FILENO,
	    .errors = STDERR_FILENO,
	};
	return finish(tar, run_in_guest(channel, &command));
}

int pull_directory(int channel, const struct guest_command *settings, const char *guest_directory,
		   const char *host_directory)
{
	// The archive comes from the guest, which may put anything into it. So we only ever unpack
	// it into a new directory of our own, where there is nothing to overwrite and no symbolic
	// link to follow.
	if (mkdir(host_directory, 0700))
		die("cannot create %s: %s (pull needs a directory that does not exist yet)",
		    host_directory, strerror(errno));

	char *pack[] = {"tar", "-C", (char *)guest_directory, "-cf", "-", ".", NULL};
	char *unpack[] = {
	    "tar",
	    "-C",
	    (char *)host_directory,
	    "--no-same-owner",
	    "--no-same-permissions",
	    "--delay-directory-restore",
	    "--no-overwrite-dir",
	    "-xf",
	    "-",
	    NULL,
	};
	struct host_tar tar = start_host_tar(unpack, STDIN_FILENO);
	signal(SIGPIPE, SIG_IGN); // if our tar gives up, writing to it fails, and we report that
	struct guest_command command = {
	    .arguments = pack,
	    .variables = settings->variables,
	    .deadline = settings->deadline,
	    .when_started = settings->when_started,
	    .input = -1,
	    .output = tar.pipe,
	    .errors = STDERR_FILENO,
	};
	return finish(tar, run_in_guest(channel, &command));
}
