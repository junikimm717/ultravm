// SPDX-License-Identifier: GPL-2.0-only
// VMs that keep their disk when they are stopped.
//
// Such a VM has the same files as an image, in the directory vms next to that of the images. But
// it writes to its disk. The snapshot only fits the disk as it was when the snapshot was taken, so
// it is good for one start. When the VM is stopped, the disk is booted once to take the next one.
#define _GNU_SOURCE
#include "kept.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <string.h>
#include <sys/file.h>
#include <unistd.h>

#include "fvm.h"
#include "home.h"
#include "image.h"
#include "vm_files.h"

#define SHUT_DOWN_TIME_LIMIT 20 // seconds. The agent kills programs after 10
#define END_TIME_LIMIT 10       // seconds until the memory of a killed VM is free
#define DISK_EXTENSION ".ext4"

static void disk_path(char *path, size_t size, const char *name)
{
	check_vm_name(name);
	snprintf(path, size, "%s/" VM_DIRECTORY "/%s" DISK_EXTENSION, fvm_home(), name);
}

bool is_kept_vm(const char *name)
{
	char disk[PATH_MAX];
	disk_path(disk, sizeof(disk), name);
	return !access(disk, F_OK);
}

static void must_be_kept(const char *name)
{
	if (!is_kept_vm(name))
		die("no VM named %s has been kept in %s (to see all: fvm ls; to make one: fvm "
		    "start --keep IMAGE %s)",
		    name, fvm_home(), name);
}

void create_kept_vm(const char *image, const char *name)
{
	check_vm_name(name);
	if (is_kept_vm(name))
		die("there already is a VM named %s (to start it: fvm start %s)", name, name);
	find_snapshot(image); // makes it if necessary
	if (!call_image_tool((char *[]){"", "keep", (char *)image, (char *)name, NULL}))
		die("could not make the VM %s", name);
}

const char *prepare_kept_vm(const char *name, struct vm_options *options)
{
	static char full_path[PATH_MAX];
	char disk[PATH_MAX];
	must_be_kept(name);
	const char *snapshot = find_kept_snapshot(name);
	disk_path(disk, sizeof(disk), name);
	if (!realpath(disk, full_path))
		die("cannot find %s: %s", disk, strerror(errno));
	options->own_disk = full_path;
	return snapshot;
}

// The hypervisor locks the disk while it runs, and Linux needs a moment to remove a killed one.
static bool wait_until_unused(const char *disk)
{
	int fd = open(disk, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return false;
	double deadline = deadline_after(END_TIME_LIMIT);
	bool is_unused;
	while (!(is_unused = !flock(fd, LOCK_EX | LOCK_NB)) && errno == EWOULDBLOCK &&
	       deadline_after(0.001) < deadline)
		usleep(5000);
	close(fd);
	return is_unused;
}

static void shut_down(const char *name, const struct guest_command *settings)
{
	int channel = connect_to_vm(name);
	if (channel < 0)
		return; // it has ended by itself
	struct guest_command command = {
	    .arguments = (char *[]){"/fastvm/agent", "shut-down", NULL},
	    .variables = settings->variables,
	    .deadline = deadline_after(SHUT_DOWN_TIME_LIMIT),
	    .input = -1,
	    .output = STDERR_FILENO,
	    .errors = STDERR_FILENO,
	};
	if (run_in_guest(channel, &command))
		fprintf(stderr,
			"fvm: %s does not respond, so it is switched off. What its programs have "
			"not written to the disk yet is lost\n",
			name);
}

int stop_kept_vm(const char *name, const char *disk, const struct guest_command *settings)
{
	char home[PATH_MAX];
	shut_down(name, settings);
	stop_vm(name);

	// We may have been called from outside of the project that it belongs to
	snprintf(home, sizeof(home), "%s", disk);
	char *directory = strstr(home, "/" VM_DIRECTORY "/");
	for (char *next = directory; next; next = strstr(next + 1, "/" VM_DIRECTORY "/"))
		directory = next;
	if (!directory)
		die("%s is not the disk of a VM", disk);
	*directory = '\0';
	setenv("FVM_HOME", home, 1);

	if (wait_until_unused(disk) &&
	    call_image_tool((char *[]){"", "prepare", (char *)name, NULL}))
		return 0;
	fprintf(stderr,
		"fvm: %s is stopped, but its next start could not be prepared. 'fvm start %s' will "
		"try again\n",
		name, name);
	return EXIT_FVM_FAILED;
}

void remove_kept_vm(const char *name)
{
	must_be_kept(name);
	if (!call_image_tool((char *[]){"", "forget", (char *)name, NULL}))
		die("could not delete the VM %s", name);
}

static bool is_running(const char *name)
{
	char disk[PATH_MAX], full_path[PATH_MAX], running[PATH_MAX];
	disk_path(disk, sizeof(disk), name);
	if (!realpath(disk, full_path) || !read_disk_path(running, sizeof(running), name) ||
	    strcmp(full_path, running))
		return false;
	int connection = connect_to_vm(name);
	close(connection);
	return connection >= 0;
}

void for_each_kept_vm(void (*function)(const char *name))
{
	char path[PATH_MAX];
	snprintf(path, sizeof(path), "%s/" VM_DIRECTORY, fvm_home());
	DIR *directory = opendir(path);
	struct dirent *entry;
	while (directory && (entry = readdir(directory))) {
		char *extension = strrchr(entry->d_name, '.');
		if (!extension || strcmp(extension, DISK_EXTENSION))
			continue;
		*extension = '\0';
		if (!is_running(entry->d_name))
			function(entry->d_name);
	}
	if (directory)
		closedir(directory);
}

static void list_kept_vm(const char *name)
{
	printf("%s\tstopped, kept\n", name);
}

void list_kept_vms(void)
{
	for_each_kept_vm(list_kept_vm);
}
