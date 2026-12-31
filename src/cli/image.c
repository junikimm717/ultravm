// SPDX-License-Identifier: GPL-2.0-only
// Finds the snapshot of an image, and has fvm-image make it again when it is out of date.
//
// Images are called by an ID. The file names/NAME says which one a name means: its first word. Who
// uses an image has a lock on its recipe, or else it is deleted once it has no name any more. See
// image_store.py, which does the rest.
//
// An image is a disk, which works on any machine, and a snapshot of a VM that has booted from it.
// The snapshot only works with the build of fvm and the CPU model that it was made with, and with
// the unchanged disk. A small file next to it, the key, says which these were.
#define _GNU_SOURCE
#include "image.h"

#include <cpuid.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdbool.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "fvm.h"
#include "home.h"

#define KEY_SIZE (PATH_MAX + 256)
#define ID_LENGTH 12
#define FIRST_LOCK_FD 10 // leaves the low numbers to those that the VM expects certain files at

static int image_lock = -1;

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
	setenv("FVM_HOME", fvm_home(), 1);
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

bool call_image_tool(char **arguments)
{
	pid_t pid = fork();
	if (pid == 0) {
		int null = open("/dev/null", O_RDWR);
		dup2(null, STDIN_FILENO);
		dup2(STDERR_FILENO, STDOUT_FILENO); // our output is for that of the command
		run_image_tool(arguments);
	}
	int status;
	return pid > 0 && waitpid(pid, &status, 0) == pid && !status;
}

static bool is_snapshot_file(const char *name)
{
	const char *extension = strrchr(name, '.');
	return strchr(name, '/') || (extension && extension != name && !strcmp(extension, ".snap"));
}

struct image_files {
	char snapshot[PATH_MAX], disk[PATH_MAX], key[PATH_MAX];
};

void for_each_image(void (*function)(const char *name))
{
	char path[PATH_MAX];
	snprintf(path, sizeof(path), "%s/names", fvm_home());
	DIR *directory = opendir(path);
	const struct dirent *entry;
	while (directory && (entry = readdir(directory)))
		if (entry->d_name[0] != '.')
			function(entry->d_name);
	if (directory)
		closedir(directory);
}

static struct image_files *find_files(const char *directory, const char *name)
{
	static struct image_files files;
	const char *home = fvm_home();
	snprintf(files.snapshot, sizeof(files.snapshot), "%s/%s/%s.snap", home, directory, name);
	snprintf(files.disk, sizeof(files.disk), "%s/%s/%s.ext4", home, directory, name);
	snprintf(files.key, sizeof(files.key), "%s/%s/%s.key", home, directory, name);
	return &files;
}

static bool is_id(const char *text)
{
	return strlen(text) == ID_LENGTH && strspn(text, "0123456789abcdef") == ID_LENGTH;
}

static bool read_name(const char *name, char *id)
{
	char path[PATH_MAX];
	snprintf(path, sizeof(path), "%s/names/%s", fvm_home(), name);
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return false;
	ssize_t length = read(fd, id, ID_LENGTH);
	close(fd);
	id[ID_LENGTH] = '\0';
	return length == ID_LENGTH && is_id(id);
}

// Returns false if there is no such name or ID.
static bool look_up(const char *name, char *id)
{
	if (is_id(name)) {
		memcpy(id, name, ID_LENGTH + 1);
		return true;
	}
	// Earlier versions of fvm had the name in the names of the files. This comes first, because
	// somebody else may be converting them right now, and we have to wait for that.
	char *convert[] = {"", "convert", NULL};
	if (!access(find_files(IMAGE_DIRECTORY, name)->disk, F_OK) && !call_image_tool(convert))
		return false;
	return read_name(name, id);
}

// Returns false if the image has been deleted.
static bool hold_image(const char *id)
{
	char path[PATH_MAX];
	if (image_lock >= 0)
		close(image_lock);
	snprintf(path, sizeof(path), "%s/" IMAGE_DIRECTORY "/%s.recipe", fvm_home(), id);
	int low = open(path, O_RDONLY | O_CLOEXEC);
	image_lock = low < 0 ? -1 : fcntl(low, F_DUPFD_CLOEXEC, FIRST_LOCK_FD);
	if (image_lock < 0)
		return false;
	close(low);
	return !flock(image_lock, LOCK_SH) && !access(find_files(IMAGE_DIRECTORY, id)->disk, F_OK);
}

bool is_image(const char *name)
{
	char id[ID_LENGTH + 1];
	return is_snapshot_file(name) || is_id(name) || read_name(name, id);
}

const char *disk_of_snapshot(const char *snapshot)
{
	static char disk[PATH_MAX];
	const char *extension = strrchr(snapshot, '.');
	if (!extension || strcmp(extension, ".snap"))
		return NULL;
	snprintf(disk, sizeof(disk), "%.*s.ext4", (int)(extension - snapshot), snapshot);
	return access(disk, R_OK) ? NULL : disk;
}

int image_lock_fd(void)
{
	return image_lock;
}

const char *find_snapshot(const char *name_or_file)
{
	if (is_snapshot_file(name_or_file))
		return name_or_file;
	char id[ID_LENGTH + 1], previous_id[ID_LENGTH + 1] = "";
	char *make[] = {"", "snap", "--if-needed", (char *)name_or_file, NULL};
	// Again if the name got another image in the meantime
	while (look_up(name_or_file, id) && strcmp(id, previous_id)) {
		memcpy(previous_id, id, sizeof(id));
		if (!hold_image(id))
			continue;
		const struct image_files *files = find_files(IMAGE_DIRECTORY, id);
		if (is_up_to_date(files->snapshot, files->key, files->disk))
			return files->snapshot;
		if (!call_image_tool(make))
			die("could not prepare the image %s (to try again: fvm image snap %s)",
			    name_or_file, name_or_file);
		files = find_files(IMAGE_DIRECTORY, id);
		if (is_up_to_date(files->snapshot, files->key, files->disk))
			return files->snapshot;
	}
	die("no image named %s in %s (to see all: fvm image ls)", name_or_file, fvm_home());
}

const char *find_kept_snapshot(const char *vm_name)
{
	const struct image_files *files = find_files(VM_DIRECTORY, vm_name);
	char *make[] = {"", "prepare", (char *)vm_name, NULL};
	if (!is_up_to_date(files->snapshot, files->key, files->disk) && !call_image_tool(make))
		die("could not prepare the VM %s. Its disk is %s", vm_name, files->disk);
	return files->snapshot;
}

void invalidate_snapshot(const char *disk)
{
	char path[PATH_MAX];
	snprintf(path, sizeof(path), "%.*s.key", (int)(strrchr(disk, '.') - disk), disk);
	if (unlink(path) && errno != ENOENT)
		die("cannot delete %s: %s", path, strerror(errno));
	*strrchr(path, '/') = '\0';
	int directory = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (directory < 0 || fsync(directory))
		die("cannot write to %s: %s", path, strerror(errno));
	close(directory);
}
