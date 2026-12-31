// SPDX-License-Identifier: GPL-2.0-only
// Copies files and directories into and out of a VM. For directories: one tar here, another in the
// VM, and a pipe between.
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
		   const char *guest_directory, const char *name)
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
	    "[ -d \"$1\" ] && [ -n \"$2\" ] && set -- \"$1/$2\"\n"
	    "mkdir -p \"$1\" && exec tar -C \"$1\" --no-same-owner -xf -",
	    "sh",
	    (char *)guest_directory,
	    (char *)name,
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
		die("cannot create %s: %s (a directory from a VM always becomes a new one here)",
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

int push_file(int channel, const struct guest_command *settings, const char *host_file,
	      const char *guest_path, const char *name)
{
	struct stat status;
	const int file = open(host_file, O_RDONLY | O_CLOEXEC);
	if (file < 0 || fstat(file, &status))
		die("cannot read %s: %s", host_file, strerror(errno));
	char *write[] = {
	    "sh",
	    "-c",
	    "case $1 in */) mkdir -p \"$1\";; esac\n"
	    "[ -d \"$1\" ] && set -- \"$1/$2\" \"$2\" \"$3\"\n"
	    "mkdir -p \"$(dirname \"$1\")\" && cat >\"$1\" && chmod \"$3\" \"$1\"",
	    "sh",
	    (char *)guest_path,
	    (char *)name,
	    status.st_mode & S_IXUSR ? "755" : "644",
	    NULL,
	};
	const struct guest_command command = {
	    .arguments = write,
	    .variables = settings->variables,
	    .deadline = settings->deadline,
	    .input = file,
	    .output = STDERR_FILENO,
	    .errors = STDERR_FILENO,
	};
	return run_in_guest(channel, &command);
}

// Appears under its name only when it is complete.
static int finish_file(int file, const char *temporary, const char *host_file, bool is_program)
{
	const mode_t mask = umask(0);
	umask(mask);
	if (!fchmod(file, (is_program ? 0777 : 0666) & ~mask) && !close(file) &&
	    !rename(temporary, host_file))
		return 0;
	fprintf(stderr, "fvm: cannot write %s: %s\n", host_file, strerror(errno));
	unlink(temporary);
	return EXIT_FVM_FAILED;
}

int pull_file(int channel, const struct guest_command *settings, const char *guest_file,
	      const char *host_file, bool is_program)
{
	char temporary[PATH_MAX];
	struct stat old;
	if (!lstat(host_file, &old) && !S_ISREG(old.st_mode))
		die("cannot write %s: it exists, and is not an ordinary file", host_file);
	if (snprintf(temporary, sizeof(temporary), "%s.XXXXXX", host_file) >=
	    (int)sizeof(temporary))
		die("the path %s is too long", host_file);
	const int file = mkostemp(temporary, O_CLOEXEC);
	if (file < 0)
		die("cannot write %s: %s", host_file, strerror(errno));
	char *read[] = {"cat", "--", (char *)guest_file, NULL};
	const struct guest_command command = {
	    .arguments = read,
	    .variables = settings->variables,
	    .deadline = settings->deadline,
	    .input = -1,
	    .output = file,
	    .errors = STDERR_FILENO,
	};
	const int status = run_in_guest(channel, &command);
	if (!status)
		return finish_file(file, temporary, host_file, is_program);
	unlink(temporary);
	return status;
}
