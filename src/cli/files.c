// SPDX-License-Identifier: GPL-2.0-only
// Copies directories into and out of a VM: one tar here, another in the VM, and a pipe between.
#define _GNU_SOURCE
#include "files.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <spawn.h>
#include <stdbool.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "fvm.h"
#include "host_program.h"

// ultravm keeps this file in each directory with results, see swarm/swarm.go.
#define SWARM_MARK "ultravm.lock"

static bool has_file(const char *directory, const char *name)
{
	char path[PATH_MAX];
	snprintf(path, sizeof(path), "%s/%s", directory, name);
	return !access(path, F_OK);
}

int push_directory(int channel, const struct guest_command *settings, const char *host_directory,
		   const char *guest_directory)
{
	// Images of the project are big, and useless in a VM. So are results of swarms, and they
	// may be changing right now.
	bool are_results = has_file(host_directory, SWARM_MARK); // then somebody does want them
	char *pack[] = {
	    "tar",
	    "-C",
	    (char *)host_directory,
	    "--exclude=./.fvm",
	    are_results ? "--exclude=./.fvm" : "--exclude-tag-all=" SWARM_MARK,
	    "-cf",
	    "-",
	    ".",
	    NULL,
	};
	char *unpack[] = {
	    "sh",
	    "-c",
	    "mkdir -p \"$1\" && exec tar -C \"$1\" --no-same-owner -xf -",
	    "sh",
	    (char *)guest_directory,
	    NULL,
	};
	struct host_program tar = start_host_program(pack, STDOUT_FILENO);
	struct guest_command command = {
	    .arguments = unpack,
	    .variables = settings->variables,
	    .deadline = settings->deadline,
	    .when_started = settings->when_started,
	    .input = tar.pipe,
	    .output = STDERR_FILENO,
	    .errors = STDERR_FILENO,
	};
	return finish_host_program(tar, run_in_guest(channel, &command));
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
	struct host_program tar = start_host_program(unpack, STDIN_FILENO);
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
	return finish_host_program(tar, run_in_guest(channel, &command));
}
