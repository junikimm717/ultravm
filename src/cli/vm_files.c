// SPDX-License-Identifier: GPL-2.0-only
// The files that belong to running VMs, in a private directory:
//   NAME.direct  a socket on which the VM accepts direct connections
//   NAME.fork    a socket for saving it while it goes on, unless its disk is a file of its own
//   NAME.pid
//   NAME.origin  what it was started from, see origin.h
//   NAME.options what it was allowed, for its branches
//   NAME.disk    the path of its disk, if it writes to a file
//   NAME.blocked what its gatekeeper has blocked, if it has one
#define _GNU_SOURCE
#include "vm_files.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <string.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include "fvm.h"

#define NAME_CHARACTERS "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.-"
#define NAME_MAX_LENGTH 40

// Refuses a directory that somebody else could have prepared for us, as is possible in /tmp.
const char *runtime_directory(void)
{
	static char directory[200];
	const char *base = getenv("XDG_RUNTIME_DIR");
	if (base && *base)
		snprintf(directory, sizeof(directory), "%s/fvm", base);
	else
		snprintf(directory, sizeof(directory), "/tmp/fvm-%u", getuid());

	struct stat info;
	mkdir(directory, 0700);
	if (lstat(directory, &info) || !S_ISDIR(info.st_mode) || info.st_uid != getuid() ||
	    info.st_mode & 077)
		die("%s must be a directory that belongs to you and that nobody else can access",
		    directory);
	return directory;
}

// While somebody holds this, nobody else starts or stops a VM. Ends when the result is closed, also
// by the end of the process.
int lock_runtime_directory(void)
{
	int directory = open(runtime_directory(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (directory < 0 || flock(directory, LOCK_EX))
		die("cannot lock %s: %s", runtime_directory(), strerror(errno));
	return directory;
}

void check_vm_name(const char *name)
{
	size_t length = strlen(name);
	if (!length || length > NAME_MAX_LENGTH || name[0] == '.' ||
	    strspn(name, NAME_CHARACTERS) != length)
		die("'%s' cannot be the name of a VM: use up to %d letters, digits and _ . - and "
		    "do not start with a dot",
		    name, NAME_MAX_LENGTH);
}

struct sockaddr_un vm_socket_address(const char *name, const char *extension)
{
	struct sockaddr_un address = {.sun_family = AF_UNIX};
	check_vm_name(name);
	int length = snprintf(address.sun_path, sizeof(address.sun_path), "%s/%s.%s",
			      runtime_directory(), name, extension);
	if (length >= (int)sizeof(address.sun_path))
		die("the path %s/%s.%s is too long: use a shorter name or XDG_RUNTIME_DIR",
		    runtime_directory(), name, extension);
	return address;
}

void vm_file_path(char *path, size_t size, const char *name, const char *extension)
{
	check_vm_name(name);
	snprintf(path, size, "%s/%s.%s", runtime_directory(), name, extension);
}

void write_vm_file(const char *name, const char *extension, const char *text)
{
	char path[PATH_MAX];
	vm_file_path(path, sizeof(path), name, extension);
	FILE *file = fopen(path, "we");
	if (!file || fprintf(file, "%s\n", text) < 0 || fclose(file))
		die("cannot write %s: %s", path, strerror(errno));
}

void forget_vm(const char *name)
{
	static const char *const extensions[] = {"direct", "fork",    "pid",    "origin",
						 "disk",   "options", "blocked"};
	for (size_t i = 0; i < sizeof(extensions) / sizeof(*extensions); i++) {
		char path[PATH_MAX];
		vm_file_path(path, sizeof(path), name, extensions[i]);
		unlink(path);
	}
}

bool read_vm_file(char *text, size_t size, const char *name, const char *extension)
{
	char path[PATH_MAX];
	vm_file_path(path, sizeof(path), name, extension);
	FILE *file = fopen(path, "re");
	if (!file)
		return false;
	bool has_text = fgets(text, size, file);
	fclose(file);
	if (has_text)
		text[strcspn(text, "\n")] = '\0';
	return has_text;
}
