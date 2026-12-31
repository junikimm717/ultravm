// SPDX-License-Identifier: GPL-2.0-only
// What a VM is started from. It is stored as lines of a key and a value.
#define _GNU_SOURCE
#include "origin.h"

#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <string.h>
#include <sys/random.h>
#include <unistd.h>

#include "fvm.h"

void add_text(struct text_list *list, const char *format, ...)
{
	va_list arguments;
	va_start(arguments, format);
	list->items = realloc(list->items, (list->count + 1) * sizeof(*list->items));
	if (!list->items || vasprintf(&list->items[list->count++], format, arguments) < 0)
		die("not enough memory");
	va_end(arguments);
}

bool has_text(const struct text_list *list, const char *text)
{
	for (int i = 0; i < list->count; i++) {
		if (!strcmp(list->items[i], text))
			return true;
	}
	return false;
}

struct origin origin_of_snapshot(const char *snapshot, const char *disk, const char *image_name)
{
	struct origin origin = {.is_of_this_build = true, .lock = -1};
	char *full_path = realpath(snapshot, NULL);
	add_text(&origin.files, "%s", full_path ? full_path : snapshot);
	free(full_path);
	if (disk) {
		origin.disk = realpath(disk, NULL);
		origin.image = origin.files.items[0];
	}
	if (image_name)
		add_text(&origin.ancestors, "image %s -", image_name);
	return origin;
}

const char *snapshot_of(const struct origin *origin)
{
	return origin->files.items[origin->files.count - 1];
}

static void read_line(struct origin *origin, const char *key, const char *value)
{
	if (!strcmp(key, "build"))
		origin->is_of_this_build = !strcmp(value, FVM_ID);
	else if (!strcmp(key, "image"))
		origin->image = strdup(value);
	else if (!strcmp(key, "disk"))
		origin->disk = strdup(value);
	else if (!strcmp(key, "file"))
		add_text(&origin->files, "%s", value);
	else if (!strcmp(key, "saved"))
		add_text(&origin->saved, "%s", value);
	else if (!strcmp(key, "ancestor"))
		add_text(&origin->ancestors, "%s", value);
}

bool read_origin(const char *path, struct origin *origin)
{
	char line[PATH_MAX + 32];
	FILE *file = fopen(path, "re");
	*origin = (struct origin){.lock = -1};
	if (!file)
		return false;
	while (fgets(line, sizeof(line), file)) {
		line[strcspn(line, "\n")] = '\0';
		char *value = strchr(line, ' ');
		if (!value)
			continue;
		*value++ = '\0';
		read_line(origin, line, value);
	}
	fclose(file);
	return true;
}

static void write_line(FILE *file, const char *key, const char *value)
{
	if (strchr(value, '\n'))
		die("the path '%s' contains a line break, which fvm cannot handle here", value);
	fprintf(file, "%s %s\n", key, value);
}

static void write_list(FILE *file, const char *key, const struct text_list *list)
{
	for (int i = 0; i < list->count; i++)
		write_line(file, key, list->items[i]);
}

void write_origin(const char *path, const struct origin *origin)
{
	char new_path[PATH_MAX];
	snprintf(new_path, sizeof(new_path), "%s.new", path);
	FILE *file = fopen(new_path, "we");
	if (!file)
		die("cannot write %s: %s", new_path, strerror(errno));
	write_line(file, "build", FVM_ID);
	if (origin->image)
		write_line(file, "image", origin->image);
	if (origin->disk)
		write_line(file, "disk", origin->disk);
	write_list(file, "file", &origin->files);
	write_list(file, "saved", &origin->saved);
	write_list(file, "ancestor", &origin->ancestors);
	if (fflush(file) || fclose(file) || rename(new_path, path))
		die("cannot write %s: %s", path, strerror(errno));
}

void make_random_id(char *id, size_t size)
{
	unsigned int random;
	if (getrandom(&random, sizeof(random), 0) != sizeof(random))
		die("cannot get random numbers: %s", strerror(errno));
	snprintf(id, size, "%08x", random);
}
