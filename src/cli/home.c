// SPDX-License-Identifier: GPL-2.0-only
// Finds the directory with the images.
//
// A project can have its own, called .fvm, like git has .git. But a snapshot has to be trusted: it
// says which files of this computer the VM gets as disks. So somebody could put a .fvm into a
// repository, and wait for others to run fvm in there. That is why "fvm init" marks what it creates
// with a secret of this user, and nothing else is accepted.
#define _GNU_SOURCE
#include "home.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdbool.h>
#include <string.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>

#include "fvm.h"

#define PROJECT_DIRECTORY ".fvm"
#define MARK_FILE "made-by-fvm-init"
#define SECRET_FILE "project-secret"
#define SECRET_LENGTH 32 // hexadecimal digits

void settings_file(char *path, size_t size, const char *name)
{
	const char *config_home = getenv("XDG_CONFIG_HOME");
	const char *home = getenv("HOME");
	if (config_home && *config_home)
		snprintf(path, size, "%s/fvm/%s", config_home, name);
	else
		snprintf(path, size, "%s/.config/fvm/%s", home ? home : "", name);
}

void make_directories_for(const char *file)
{
	char path[PATH_MAX];
	snprintf(path, sizeof(path), "%s", file);
	for (char *slash = strchr(path + 1, '/'); slash; slash = strchr(slash + 1, '/')) {
		*slash = '\0';
		if (mkdir(path, 0700) && errno != EEXIST)
			die("cannot create %s: %s", path, strerror(errno));
		*slash = '/';
	}
}

static bool read_secret(const char *path, char *secret)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return false;
	ssize_t length = read(fd, secret, SECRET_LENGTH);
	close(fd);
	return length == SECRET_LENGTH;
}

static void write_new_file(const char *path, const char *text, size_t length)
{
	int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
	if (fd < 0 || write(fd, text, length) != (ssize_t)length || close(fd))
		die("cannot write %s: %s", path, strerror(errno));
}

static void create_secret(const char *path)
{
	unsigned char random[SECRET_LENGTH / 2];
	char secret[SECRET_LENGTH + 1];
	if (getrandom(random, sizeof(random), 0) != sizeof(random))
		die("cannot get random numbers: %s", strerror(errno));
	for (size_t i = 0; i < sizeof(random); i++)
		sprintf(secret + 2 * i, "%02x", random[i]);
	make_directories_for(path);
	write_new_file(path, secret, SECRET_LENGTH);
}

static bool is_ours(const char *directory)
{
	char path[PATH_MAX], wanted[SECRET_LENGTH], found[SECRET_LENGTH];
	settings_file(path, sizeof(path), SECRET_FILE);
	if (!read_secret(path, wanted))
		return false;
	snprintf(path, sizeof(path), "%s/" MARK_FILE, directory);
	return read_secret(path, found) && !memcmp(wanted, found, SECRET_LENGTH);
}

// Other programs also have a directory of that name. Those are none of our business.
static bool has_images(const char *directory)
{
	char path[PATH_MAX];
	snprintf(path, sizeof(path), "%s/images", directory);
	return !access(path, F_OK);
}

// Looks in the current directory and all above it.
static bool find_project(char *path)
{
	char directory[PATH_MAX];
	if (!getcwd(directory, sizeof(directory)))
		return false;
	for (;;) {
		snprintf(path, PATH_MAX, "%s/" PROJECT_DIRECTORY, directory);
		if (!access(path, F_OK)) {
			if (is_ours(path))
				return true;
			if (has_images(path))
				die("%s was not made by 'fvm init' on this computer. Images of "
				    "others can be dangerous, so delete it, or set FVM_HOME to use "
				    "another directory",
				    path);
		}
		char *slash = strrchr(directory, '/');
		if (!*directory || !slash)
			return false;
		*slash = '\0';
	}
}

const char *fvm_home(void)
{
	static char path[PATH_MAX];
	const char *chosen = getenv("FVM_HOME");
	const char *data_home = getenv("XDG_DATA_HOME");
	const char *home = getenv("HOME");
	if (chosen && *chosen)
		snprintf(path, sizeof(path), "%s", chosen);
	else if (find_project(path))
		return path;
	else if (data_home && *data_home)
		snprintf(path, sizeof(path), "%s/fvm", data_home);
	else
		snprintf(path, sizeof(path), "%s/.local/share/fvm", home ? home : "");
	return path;
}

void init_project(void)
{
	char secret_path[PATH_MAX], secret[SECRET_LENGTH];
	if (is_ours(PROJECT_DIRECTORY)) {
		puts("This directory already has a " PROJECT_DIRECTORY " for its images.");
		return;
	}
	if (mkdir(PROJECT_DIRECTORY, 0700))
		die("cannot create " PROJECT_DIRECTORY ": %s", strerror(errno));
	settings_file(secret_path, sizeof(secret_path), SECRET_FILE);
	if (access(secret_path, F_OK))
		create_secret(secret_path);
	if (!read_secret(secret_path, secret))
		die("cannot read %s", secret_path);
	write_new_file(PROJECT_DIRECTORY "/" MARK_FILE, secret, SECRET_LENGTH);
	write_new_file(PROJECT_DIRECTORY "/.gitignore", "*\n", 2);
	puts(
	    "Images that are built or used in this directory are now kept in its " PROJECT_DIRECTORY
	    ".\nTo get rid of them, delete it.");
}
