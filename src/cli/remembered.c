// SPDX-License-Identifier: GPL-2.0-only
// The options that a running VM was started with. They are stored as lines of a key and a value.
#define _GNU_SOURCE
#include "remembered.h"

#include <errno.h>
#include <limits.h>
#include <string.h>

#include "fvm.h"
#include "vm_files.h"

#define MAX_VALUE 4096

void remember_options(const char *name, const struct vm_options *options)
{
	char path[PATH_MAX];
	vm_file_path(path, sizeof(path), name, "options");
	FILE *file = fopen(path, "we");
	if (!file)
		die("cannot write %s: %s", path, strerror(errno));
	fprintf(file, "budget %s\n", options->write_budget);
	if (options->network)
		fprintf(file, "network %s\n", options->network);
	if (options->report_blocked)
		fprintf(file, "report yes\n");
	for (int i = 0; i < options->allowed.count; i++)
		fprintf(file, "allow %s\n", options->allowed.entries[i]);
	if (fclose(file))
		die("cannot write %s: %s", path, strerror(errno));
}

static void use_line(struct vm_options *options, const char *key, const char *value,
		     bool has_write_budget, bool has_network)
{
	if (!strcmp(key, "budget") && !has_write_budget)
		options->write_budget = strdup(value);
	else if (!strcmp(key, "network") && !has_network)
		options->network = strdup(value);
	else if (!strcmp(key, "report"))
		options->report_blocked = true;
	else if (!strcmp(key, "allow") && !has_network)
		allow_server(&options->allowed, strdup(value));
}

void use_remembered_options(const char *name, struct vm_options *options, bool has_write_budget)
{
	char path[PATH_MAX], line[MAX_VALUE];
	const bool has_network = options->network || options->allowed.count;
	vm_file_path(path, sizeof(path), name, "options");
	FILE *file = fopen(path, "re");
	if (!file)
		die("cannot read %s: %s", path, strerror(errno));
	while (fgets(line, sizeof(line), file)) {
		line[strcspn(line, "\n")] = '\0';
		char *value = strchr(line, ' ');
		if (!value)
			continue;
		*value++ = '\0';
		use_line(options, line, value, has_write_budget, has_network);
	}
	fclose(file);
}
