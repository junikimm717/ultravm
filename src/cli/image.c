// SPDX-License-Identifier: GPL-2.0-only
// Finds the snapshot of a named image, and has fvm-image make it again when it is out of date.
//
// An image is a disk, which works on any machine, and a snapshot of a VM that has booted from it.
// The snapshot only works with the build of fvm and the CPU model that it was made with, and with
// the unchanged disk. A small file next to it, the key, says which these were.
#define _GNU_SOURCE
#include "image.h"

#include <cpuid.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdbool.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "fvm.h"

#define KEY_SIZE (PATH_MAX + 256)

void path_next_to_fvm(char *path, size_t size, const char *program)
{
	char self[PATH_MAX];
	ssize_t length = readlink("/proc/self/exe", self, sizeof(self) - 1);
	if (length < 0)
		die("cannot find out where fvm is installed: %s", strerror(errno));
	self[length] = '\0';
	*strrchr(self, '/') = '\0';
	snprintf(path, size, "%s/%s", self, program);
}

noreturn void run_image_tool(char **arguments)
{
	char tool[PATH_MAX + 16];
	path_next_to_fvm(tool, sizeof(tool), "fvm-image");
	arguments[0] = tool;
	execv(tool, arguments);
	die("cannot run %s: %s", tool, strerror(errno));
}

/* The snapshot names its disk by its full path, so that is part of the key: a copied image
   directory must not go on using the disk of the original. */
static void make_key(char *key, size_t size, const char *disk)
{
	char full_path[PATH_MAX];
	if (!realpath(disk, full_path))
		die("cannot find %s: %s", disk, strerror(errno));
	unsigned int name[3][4] = {0};
	for (unsigned int i = 0; i < 3; i++)
		__get_cpuid(0x80000002 + i, &name[i][0], &name[i][1], &name[i][2], &name[i][3]);
	unsigned int family_and_model = 0, unused;
	__get_cpuid(1, &family_and_model, &unused, &unused, &unused);

	struct stat info;
	if (stat(disk, &info))
		die("cannot read %s: %s", disk, strerror(errno));
	snprintf(key, size, "%s\n%.48s %x\n%lld %lld.%09ld\n%s\n", FVM_ID, (char *)name,
		 family_and_model, (long long)info.st_size, (long long)info.st_mtim.tv_sec,
		 info.st_mtim.tv_nsec, full_path);
}

void print_snapshot_key(const char *disk)
{
	char key[KEY_SIZE];
	make_key(key, sizeof(key), disk);
	fputs(key, stdout);
}

static bool is_up_to_date(const char *snapshot, const char *key_file, const char *disk)
{
	char wanted[KEY_SIZE], found[KEY_SIZE];
	make_key(wanted, sizeof(wanted), disk);
	int fd = open(key_file, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return false;
	ssize_t length = read(fd, found, sizeof(found));
	close(fd);
	return length == (ssize_t)strlen(wanted) && !memcmp(found, wanted, length) &&
	       !access(snapshot, R_OK);
}

static void make_snapshot(const char *name)
{
	pid_t pid = fork();
	if (pid == 0) {
		int null = open("/dev/null", O_RDWR);
		dup2(null, STDIN_FILENO);
		dup2(STDERR_FILENO, STDOUT_FILENO); // our output is for that of the command
		run_image_tool((char *[]){"", "snap", "--if-needed", (char *)name, NULL});
	}
	int status;
	if (pid < 0 || waitpid(pid, &status, 0) != pid || status)
		die("could not prepare the image %s (to try again: fvm image snap %s)", name, name);
}

// fvm-image looks in the same place.
static void image_directory(char *path, size_t size)
{
	const char *fvm_home = getenv("FVM_HOME");
	const char *data_home = getenv("XDG_DATA_HOME");
	const char *home = getenv("HOME");
	if (fvm_home && *fvm_home)
		snprintf(path, size, "%s/images", fvm_home);
	else if (data_home && *data_home)
		snprintf(path, size, "%s/fvm/images", data_home);
	else
		snprintf(path, size, "%s/.local/share/fvm/images", home ? home : "");
}

static bool is_snapshot_file(const char *name)
{
	const char *extension = strrchr(name, '.');
	return strchr(name, '/') || (extension && extension != name && !strcmp(extension, ".snap"));
}

const char *find_snapshot(const char *name_or_file)
{
	if (is_snapshot_file(name_or_file))
		return name_or_file;

	static char snapshot[PATH_MAX];
	char directory[PATH_MAX], disk[PATH_MAX], key_file[PATH_MAX];
	image_directory(directory, sizeof(directory));
	snprintf(snapshot, sizeof(snapshot), "%s/%s.snap", directory, name_or_file);
	snprintf(disk, sizeof(disk), "%s/%s.ext4", directory, name_or_file);
	snprintf(key_file, sizeof(key_file), "%s/%s.key", directory, name_or_file);

	if (access(disk, F_OK))
		die("no image named %s (to see all: fvm image ls)", name_or_file);
	if (!is_up_to_date(snapshot, key_file, disk))
		make_snapshot(name_or_file);
	return snapshot;
}
