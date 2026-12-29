// SPDX-License-Identifier: GPL-2.0-only
// The file with the limits. It has one line for each, in the form that "fvm limits" takes as well.
#include "limits.h"

#include <errno.h>
#include <limits.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "fvm.h"

#define LIMITS_FILE "limits"

void limits_directory_file(char *path, size_t size, const char *name)
{
	const char *config_home = getenv("XDG_CONFIG_HOME");
	const char *home = getenv("HOME");
	if (config_home && *config_home)
		snprintf(path, size, "%s/fvm/%s", config_home, name);
	else
		snprintf(path, size, "%s/.config/fvm/%s", home ? home : "", name);
}

static bool parse_amount(const char *text, long *amount)
{
	char *end;
	if (!strcmp(text, "none")) {
		*amount = 0;
		return true;
	}
	errno = 0;
	*amount = strtol(text, &end, 10);
	return end != text && !*end && !errno && *amount > 0;
}

static bool parse_limit(struct limits *limits, const char *text)
{
	const char *vms = "vms=", *memory = "memory=";
	if (!strncmp(text, vms, strlen(vms)))
		return parse_amount(text + strlen(vms), &limits->vms);
	if (!strncmp(text, memory, strlen(memory)))
		return parse_amount(text + strlen(memory), &limits->memory_mib);
	return false;
}

bool load_limits(struct limits *limits)
{
	char path[PATH_MAX], line[100];
	*limits = (struct limits){0};
	limits_directory_file(path, sizeof(path), LIMITS_FILE);
	FILE *file = fopen(path, "re");
	if (!file && (errno == ENOENT || errno == ENOTDIR))
		return false;
	if (!file)
		die("cannot read %s: %s", path, strerror(errno));
	while (fgets(line, sizeof(line), file)) {
		line[strcspn(line, "\n")] = '\0';
		if (!parse_limit(limits, line))
			die("%s has a line that is not a limit: '%s' (to start over, delete it)",
			    path, line);
	}
	fclose(file);
	return limits->vms || limits->memory_mib;
}

static void make_directories(const char *file)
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

// Replaces the file as a whole, because waiting VMs read it all the time.
static void save_limits(const struct limits *limits)
{
	char path[PATH_MAX], new_path[PATH_MAX];
	limits_directory_file(path, sizeof(path), LIMITS_FILE);
	limits_directory_file(new_path, sizeof(new_path), LIMITS_FILE ".new");
	make_directories(path);
	FILE *file = fopen(new_path, "we");
	if (!file)
		die("cannot write %s: %s", new_path, strerror(errno));
	if (limits->vms)
		fprintf(file, "vms=%ld\n", limits->vms);
	if (limits->memory_mib)
		fprintf(file, "memory=%ld\n", limits->memory_mib);
	if (fclose(file) || rename(new_path, path))
		die("cannot write %s: %s", path, strerror(errno));
}

void change_limits(char **arguments)
{
	struct limits limits;
	load_limits(&limits);
	for (; *arguments; arguments++) {
		if (!parse_limit(&limits, *arguments))
			die("'%s' is not a limit: use vms=NUMBER, memory=MIB, or none instead of "
			    "the number",
			    *arguments);
	}
	save_limits(&limits);
}
