// SPDX-License-Identifier: GPL-2.0-only
// fvm cp: copies files and directories between this computer and a running VM.
#define _GNU_SOURCE
#include "copy.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdbool.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "files.h"
#include "fvm.h"
#include "vm.h"

// What the VM says about a path
enum kind { DIRECTORY = 10, PROGRAM, FILE_WITH_DATA, NOTHING };

struct place {
	char vm[NAME_MAX + 1]; // empty: on this computer, and there is no path
	char path[PATH_MAX];
};

// Like scp: a path of this computer that has a colon needs a slash before it, as in ./a:b
static struct place parse_place(const char *text)
{
	struct place place = {0};
	const size_t length = strcspn(text, ":/");
	if (text[length] != ':' || !length || length >= sizeof(place.vm))
		return place;
	memcpy(place.vm, text, length);
	const char *path = text + length + 1;
	if (path[0] == '~' && (!path[1] || path[1] == '/'))
		path += path[1] ? 2 : 1;
	// Commands start in the home directory, so other paths are relative to that
	const char *start = *path == '/' ? "" : HOME_IN_VM "/";
	if (snprintf(place.path, sizeof(place.path), "%s%s", start, path) >=
	    (int)sizeof(place.path))
		die("the path in %s is too long", place.vm);
	return place;
}

// The last part of a path. Empty if it is not a name, such as in "project/." or "..": then the
// contents of the directory are meant.
static const char *name_in(const char *path, char name[NAME_MAX + 1])
{
	size_t end = strlen(path);
	while (end && path[end - 1] == '/')
		end--;
	size_t start = end;
	while (start && path[start - 1] != '/')
		start--;
	if (end - start > NAME_MAX)
		die("the name in %s is too long", path);
	memcpy(name, path + start, end - start);
	name[end - start] = '\0';
	if (!strcmp(name, ".") || !strcmp(name, ".."))
		name[0] = '\0';
	return name;
}

static int copy_in(const char *source, const struct place *target,
		   const struct guest_command *settings)
{
	char name[NAME_MAX + 1];
	struct stat status;
	if (stat(source, &status))
		die("cannot copy %s: %s", source, strerror(errno));
	if (!S_ISDIR(status.st_mode) && !S_ISREG(status.st_mode))
		die("cannot copy %s: it is neither a file nor a directory", source);
	name_in(source, name);
	const int channel = connect_or_die(target->vm);
	if (S_ISDIR(status.st_mode))
		return push_directory(channel, settings, source, target->path, name);
	return push_file(channel, settings, source, target->path, name);
}

static enum kind kind_in_vm(const struct place *place, const struct guest_command *settings)
{
	char *arguments[] = {
	    "sh",
	    "-c",
	    "[ -d \"$1\" ] && exit 10; [ -f \"$1\" ] || exit 13; [ -x \"$1\" ] && exit 11; exit 12",
	    "sh",
	    (char *)place->path,
	    NULL,
	};
	const struct guest_command command = {
	    .arguments = arguments,
	    .variables = settings->variables,
	    .deadline = settings->deadline,
	    .input = -1,
	    .output = STDERR_FILENO,
	    .errors = STDERR_FILENO,
	};
	const int status = run_in_guest(connect_or_die(place->vm), &command);
	if (status < DIRECTORY || status > NOTHING)
		exit(status ? status : EXIT_FVM_FAILED);
	return status;
}

static int copy_out(const struct place *source, const char *target,
		    const struct guest_command *settings)
{
	char name[NAME_MAX + 1], inside[PATH_MAX];
	struct stat status;
	const enum kind kind = kind_in_vm(source, settings);
	if (kind == NOTHING)
		die("there is no file or directory %s in %s", source->path, source->vm);
	name_in(source->path, name);
	if (*name && !stat(target, &status) && S_ISDIR(status.st_mode)) {
		if (snprintf(inside, sizeof(inside), "%s/%s", target, name) >= (int)sizeof(inside))
			die("the path %s is too long", target);
		target = inside;
	}
	const int channel = connect_or_die(source->vm);
	if (kind == DIRECTORY)
		return pull_directory(channel, settings, source->path, target);
	return pull_file(channel, settings, source->path, target, kind == PROGRAM);
}

int copy(const char *source, const char *target, const struct guest_command *settings)
{
	const struct place from = parse_place(source), to = parse_place(target);
	if (!*from.vm && !*to.vm)
		die("one of the two has to be in a VM, such as job1:/work");
	if (*from.vm && *to.vm)
		die("cannot copy from one VM to another; copy to this computer first");
	return *to.vm ? copy_in(source, &to, settings) : copy_out(&from, target, settings);
}
