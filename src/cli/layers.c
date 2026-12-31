// SPDX-License-Identifier: GPL-2.0-only
// Keeps the files that running VMs are saved to by fvm fork and fvm checkpoint.
//
// In the same directory as the images, there are two more:
//   layers/ID.snap         a layer: what has changed in a VM since the older ones. See
//                          src/vmm/layers.h
//   layers/ID.origin       which files it needs, see origin.h
//   layers/IMAGE-INODE.*   other names for the files of images, so that layers do not depend on
//                          what happens to the image
//   checkpoints/NAME       the ID of a layer
//
// Every VM that needs a layer has a lock on it: the one that was started from it, and also the one
// that has written it, because its next layers are based on that. A layer is deleted when it has
// neither a lock nor a name, and no other one needs it.
#define _GNU_SOURCE
#include "layers.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include "fvm.h"
#include "home.h"
#include "image.h"
#include "kept.h"
#include "setup.h"
#include "vm_files.h"

#define LAYER_DIRECTORY "layers"
#define CHECKPOINT_DIRECTORY "checkpoints"
#define FIRST_FREE_FD 10 // leaves the low numbers to those that the VM expects certain files at

static void make_directory(const char *path)
{
	if (mkdir(path, 0700) && errno != EEXIST)
		die("cannot create %s: %s", path, strerror(errno));
}

void home_of_file(char *home, size_t size, const char *file)
{
	snprintf(home, size, "%s", file);
	for (int i = 0; i < 2; i++) {
		char *slash = strrchr(home, '/');
		if (!slash)
			die("%s is not in a directory of fvm", file);
		*slash = '\0';
	}
}

static int lock_directory(const char *path)
{
	int directory = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (directory < 0 || flock(directory, LOCK_EX))
		die("cannot lock %s: %s", path, strerror(errno));
	return directory;
}

void origin_path_of_layer(char *path, size_t size, const char *layer_path)
{
	snprintf(path, size, "%.*s.origin", (int)(strrchr(layer_path, '.') - layer_path),
		 layer_path);
}

// ---- new layers

// Replaces the path of a file of an image by another name for the same file. The number in it tells
// apart the snapshots that an image has had one after another.
static void link_image_file(char **path, const char *directory)
{
	char new_path[PATH_MAX];
	const char *base = strrchr(*path, '/') + 1;
	const char *extension = strrchr(base, '.');
	struct stat info;
	size_t length = strlen(directory);
	if (!strncmp(*path, directory, length) && (*path)[length] == '/')
		return;
	if (stat(*path, &info))
		die("the image that the VM was started from is gone: %s", *path);
	snprintf(new_path, sizeof(new_path), "%s/%.*s-%lu%s", directory, (int)(extension - base),
		 base, (unsigned long)info.st_ino, extension);
	if (link(*path, new_path) && errno != EEXIST)
		die("cannot create a hard link to %s in %s: %s", *path, directory, strerror(errno));
	*path = strdup(new_path);
}

static int open_layer(const char *path, int flags)
{
	int low = open(path, flags | O_CLOEXEC, 0600);
	int fd = low < 0 ? -1 : fcntl(low, F_DUPFD_CLOEXEC, FIRST_FREE_FD);
	int error = errno;
	close(low);
	errno = error;
	return fd;
}

struct new_layer create_layer(struct origin *origin)
{
	char home[PATH_MAX], directory[PATH_MAX], origin_path[PATH_MAX], id[9];
	struct new_layer layer;
	umask(077);
	home_of_file(home, sizeof(home), snapshot_of(origin));
	snprintf(directory, sizeof(directory), "%s/" LAYER_DIRECTORY, home);
	make_directory(directory);
	int lock = lock_directory(directory);
	link_image_file(&origin->files.items[0], directory);
	link_image_file(&origin->disk, directory);
	make_random_id(id, sizeof(id));
	snprintf(layer.path, sizeof(layer.path), "%s/%s.snap", directory, id);
	layer.writing = open_layer(layer.path, O_RDWR | O_CREAT | O_EXCL);
	layer.reading = layer.writing < 0 ? -1 : open_layer(layer.path, O_RDONLY);
	if (layer.reading < 0 || flock(layer.reading, LOCK_SH))
		die("cannot create %s: %s", layer.path, strerror(errno));
	origin_path_of_layer(origin_path, sizeof(origin_path), layer.path);
	write_origin(origin_path, origin);
	close(lock);
	return layer;
}

void finish_layer(const char *path, const struct origin *origin)
{
	char origin_path[PATH_MAX];
	origin_path_of_layer(origin_path, sizeof(origin_path), path);
	write_origin(origin_path, origin);
}

void delete_layer(const char *path)
{
	char origin_path[PATH_MAX];
	origin_path_of_layer(origin_path, sizeof(origin_path), path);
	unlink(path);
	unlink(origin_path);
}

// ---- checkpoints

static void checkpoint_path(char *path, size_t size, const char *name)
{
	check_vm_name(name);
	snprintf(path, size, "%s/" CHECKPOINT_DIRECTORY "/%s", fvm_home(), name);
}

bool is_checkpoint(const char *name)
{
	char path[PATH_MAX];
	checkpoint_path(path, sizeof(path), name);
	return !access(path, F_OK);
}

void check_checkpoint_name(const char *name)
{
	check_vm_name(name);
	if (is_checkpoint(name))
		die("there already is a checkpoint named %s (to delete it: fvm rm %s)", name, name);
	if (is_kept_vm(name))
		die("there already is a VM named %s that keeps its disk", name);
	if (find_setup(name))
		die("there already is a setup named %s", name);
	if (is_image(name))
		die("%s would be the name of an image", name);
}

static void persist(const char *path)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0 || fsync(fd))
		die("cannot write %s to the disk: %s", path, strerror(errno));
	close(fd);
}

static void persist_layer(const char *path)
{
	char origin_path[PATH_MAX];
	struct origin origin;
	origin_path_of_layer(origin_path, sizeof(origin_path), path);
	persist(path);
	persist(origin_path);
	if (!read_origin(origin_path, &origin))
		die("cannot read %s", origin_path);
	for (int i = 0; i < origin.files.count; i++)
		persist(origin.files.items[i]);
	char *directory = origin_path;
	*strrchr(directory, '/') = '\0';
	persist(directory);
}

void name_checkpoint(const char *name, const char *layer_path)
{
	char path[PATH_MAX], directory[PATH_MAX];
	persist_layer(layer_path);
	snprintf(directory, sizeof(directory), "%s/" CHECKPOINT_DIRECTORY, fvm_home());
	make_directory(directory);
	checkpoint_path(path, sizeof(path), name);
	FILE *file = fopen(path, "wxe");
	if (!file || fprintf(file, "%s\n", layer_path) < 0 || fflush(file) || fsync(fileno(file)))
		die("cannot write %s: %s", path, strerror(errno));
	fclose(file);
	persist(directory);
}

static bool read_checkpoint(const char *path, char *layer_path)
{
	FILE *file = fopen(path, "re");
	bool is_there = file && fgets(layer_path, PATH_MAX, file);
	if (file)
		fclose(file);
	if (is_there)
		layer_path[strcspn(layer_path, "\n")] = '\0';
	return is_there;
}

// Returns -1 if it has been deleted.
static int hold_layer(const char *path)
{
	struct stat info;
	int fd = open_layer(path, O_RDONLY);
	if (fd >= 0 && !flock(fd, LOCK_SH) && !fstat(fd, &info) && info.st_nlink)
		return fd;
	close(fd);
	return -1;
}

bool find_checkpoint(const char *name, struct origin *origin)
{
	char path[PATH_MAX], layer_path[PATH_MAX], origin_path[PATH_MAX];
	snprintf(path, sizeof(path), "%s/" CHECKPOINT_DIRECTORY "/%s", fvm_home(), name);
	if (strchr(name, '/') || !read_checkpoint(path, layer_path))
		return false;
	int lock = hold_layer(layer_path);
	origin_path_of_layer(origin_path, sizeof(origin_path), layer_path);
	if (lock < 0 || !read_origin(origin_path, origin))
		die("the files of the checkpoint %s are gone (to delete it: fvm rm %s)", name,
		    name);
	if (!origin->is_of_this_build)
		die("the checkpoint %s was made by another version of fvm, and only works with "
		    "that (to delete it: fvm rm %s)",
		    name, name);
	origin->lock = lock;
	add_text(&origin->files, "%s", layer_path);
	add_text(&origin->ancestors, "checkpoint %s %s", name, strrchr(layer_path, '/') + 1);
	return true;
}

void remove_checkpoint(const char *name)
{
	char path[PATH_MAX], layer_path[PATH_MAX];
	checkpoint_path(path, sizeof(path), name);
	bool is_readable = read_checkpoint(path, layer_path);
	if (unlink(path))
		die("cannot delete %s: %s", path, strerror(errno));
	if (is_readable)
		delete_unused_layers(layer_path);
}

void for_each_checkpoint(const char *home,
			 void (*function)(const char *name, const char *layer_path))
{
	char directory_path[PATH_MAX], path[PATH_MAX], layer_path[PATH_MAX];
	snprintf(directory_path, sizeof(directory_path), "%s/" CHECKPOINT_DIRECTORY, home);
	DIR *directory = opendir(directory_path);
	struct dirent *entry;
	while (directory && (entry = readdir(directory))) {
		snprintf(path, sizeof(path), "%s/%s", directory_path, entry->d_name);
		if (entry->d_name[0] != '.' && read_checkpoint(path, layer_path))
			function(entry->d_name, layer_path);
	}
	if (directory)
		closedir(directory);
}

// ---- deleting

static struct text_list needed; // paths

static void need_named_layer(const char *name, const char *layer_path)
{
	(void)name;
	add_text(&needed, "%s", layer_path);
}

static bool is_locked(const char *path)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	bool locked = fd >= 0 && flock(fd, LOCK_EX | LOCK_NB) && errno == EWOULDBLOCK;
	close(fd);
	return locked;
}

static void need_origin(const char *layer_path)
{
	char origin_path[PATH_MAX];
	struct origin origin;
	origin_path_of_layer(origin_path, sizeof(origin_path), layer_path);
	add_text(&needed, "%s", origin_path);
	if (!read_origin(origin_path, &origin))
		return;
	for (int i = 0; i < origin.files.count; i++)
		add_text(&needed, "%s", origin.files.items[i]);
	for (int i = 0; i < origin.saved.count; i++)
		add_text(&needed, "%s", origin.saved.items[i]);
	if (origin.disk)
		add_text(&needed, "%s", origin.disk);
}

// Everything in the directory, as full paths
static struct text_list list_files(const char *path)
{
	struct text_list files = {0};
	DIR *directory = opendir(path);
	struct dirent *entry;
	while (directory && (entry = readdir(directory))) {
		if (entry->d_name[0] != '.')
			add_text(&files, "%s/%s", path, entry->d_name);
	}
	if (directory)
		closedir(directory);
	return files;
}

static int compare_texts(const void *a, const void *b)
{
	return strcmp(*(char *const *)a, *(char *const *)b);
}

// Nobody can begin to use a layer without a name, except for those who have a lock on it already.
// So what is unused now stays unused.
void delete_unused_layers(const char *file)
{
	char home[PATH_MAX], directory[PATH_MAX];
	home_of_file(home, sizeof(home), file);
	snprintf(directory, sizeof(directory), "%s/" LAYER_DIRECTORY, home);
	if (access(directory, F_OK))
		return;
	int lock = lock_directory(directory);
	needed = (struct text_list){0};
	for_each_checkpoint(home, need_named_layer);
	const struct text_list files = list_files(directory);
	for (int i = 0; i < files.count; i++) {
		if (is_locked(files.items[i]))
			add_text(&needed, "%s", files.items[i]);
	}
	const int root_count = needed.count;
	for (int i = 0; i < root_count; i++)
		need_origin(needed.items[i]);
	qsort(needed.items, needed.count, sizeof(*needed.items), compare_texts);
	for (int i = 0; i < files.count; i++) {
		if (!bsearch(&files.items[i], needed.items, needed.count, sizeof(*needed.items),
			     compare_texts))
			unlink(files.items[i]);
	}
	close(lock);
}
