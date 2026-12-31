// SPDX-License-Identifier: GPL-2.0-only
// Setups: options for fvm run and start that have a name, in the file fvm.toml of a project.
//
// The file may come with a repository of others. So it can only say what its VMs get from the
// directory it is in, and nothing else of this computer.
#define _GNU_SOURCE
#include "setup.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include "allowlist.h"
#include "fvm.h"
#include "toml_file.h"

#define FILE_NAME "fvm.toml"
#define ALL_SERVERS "*"
#define NOTHING "none"

struct setting {
	const char *name;
	bool is_list;
	void (*read)(struct setup *setup, char **items); // exits with a message if they are wrong
	const char *without;                             // what holds if it is not set
	const char *meaning;
	const char *example;
};

static struct toml_file file;

// ---- the settings

static void read_image(struct setup *setup, char **items)
{
	if (!*items[0])
		die("the name of the image is empty");
	setup->image = items[0];
}

static void read_network(struct setup *setup, char **items)
{
	struct allowlist list = {0};
	setup->servers = items;
	for (; *items; items++) {
		if (!strcmp(*items, ALL_SERVERS))
			setup->all_servers = true;
		else
			allow_server(&list, *items);
	}
}

static void read_copy(struct setup *setup, char **items)
{
	char base[PATH_MAX], wanted[PATH_MAX], path[PATH_MAX];
	snprintf(base, sizeof(base), "%s", file.path);
	*strrchr(base, '/') = '\0';
	snprintf(wanted, sizeof(wanted), "%s/%s", base, items[0]);
	if (items[0][0] == '/' || !realpath(*base ? base : "/", base) || !realpath(wanted, path))
		die("copy needs a directory that exists, as a path from the one with " FILE_NAME
		    ", not '%s'",
		    items[0]);
	size_t length = strlen(base);
	if (strncmp(path, base, length) || (path[length] && path[length] != '/'))
		die("copy = \"%s\" leads out of %s, which " FILE_NAME " cannot do. For a single "
		    "run: fvm run -i",
		    items[0], base);
	setup->copy = strdup(path);
}

static void read_directory(struct setup *setup, char **items)
{
	if (items[0][0] != '/')
		die("directory needs a path in the VM that starts with /, not '%s'", items[0]);
	setup->directory = items[0];
}

// Returns the number times that of its unit, or -1.
static double read_amount(const char *text, const char *units, const double *factors)
{
	char *end;
	double number = strtod(text, &end);
	const char *unit = *end ? strchr(units, *end) : NULL;
	if (*text < '0' || *text > '9' || !unit || end[1] || number <= 0 || number > 1e9)
		return -1;
	return number * factors[unit - units];
}

static void read_time(struct setup *setup, char **items)
{
	setup->time = read_amount(items[0], "smh", (double[]){1, 60, 3600});
	setup->time_text = items[0];
	if (setup->time < 0)
		die("time needs a number with s, m or h, such as 90s or 10m, not '%s'", items[0]);
}

static void read_disk(struct setup *setup, char **items)
{
	static char mib[32];
	double amount = read_amount(items[0], "MG", (double[]){1, 1024});
	if (amount < 1)
		die("disk needs a number with M or G, such as 500M or 8G, not '%s'", items[0]);
	snprintf(mib, sizeof(mib), "%.0f", amount);
	setup->disk = mib;
}

static void read_variables(struct setup *setup, char **items)
{
	setup->variables = items;
	for (; *items; items++) {
		if (!strchr(*items, '=') || **items == '=')
			die("env needs NAME=VALUE, not '%s'", *items);
	}
}

static const struct setting settings[] = {
    {"image", false, read_image, "", "what is installed in the VM", "dev"},
    {"network", true, read_network, "nothing", "servers it may reach; '*' for all", "pypi.org"},
    {"copy", false, read_copy, "nothing", "a directory to copy into it first", "."},
    {"directory", false, read_directory, "/work with copy, else /", "where commands run", "/src"},
    {"time", false, read_time, "no limit", "when to end a command", "10m"},
    {"disk", false, read_disk, "4G", "how much it may write", "8G"},
    {"env", true, read_variables, "nothing", "environment variables", "CI=1"},
};
#define SETTING_COUNT (sizeof(settings) / sizeof(*settings))

// How many letters have to change, up to a few. Good enough for finding typing mistakes.
static int difference(const char *a, const char *b)
{
	if (!*a || !*b)
		return strlen(a) + strlen(b);
	if (*a == *b)
		return difference(a + 1, b + 1);
	if (strlen(a) + strlen(b) > 24)
		return 100;
	int changed = difference(a + 1, b + 1);
	int added = difference(a, b + 1);
	int removed = difference(a + 1, b);
	int least = changed < added ? changed : added;
	return 1 + (least < removed ? least : removed);
}

// line is that of the file, or 0 if the user has just typed it.
static const struct setting *find_setting(const char *name, int line)
{
	const char *closest = NULL;
	for (size_t i = 0; i < SETTING_COUNT; i++) {
		if (!strcmp(settings[i].name, name))
			return &settings[i];
		if (difference(settings[i].name, name) <= 2)
			closest = settings[i].name;
	}
	fputs("fvm: ", stderr);
	if (line)
		fprintf(stderr, "%s, line %d: ", file.path, line);
	fprintf(stderr, "there is no setting '%s'", name);
	if (closest)
		fprintf(stderr, ". Did you mean %s?\n", closest);
	else
		fputs(" (to see all: fvm show)\n", stderr);
	exit(EXIT_FVM_FAILED);
}

// ---- the file

// Returns false if there is no such file. Then the path is where a new one would be.
static bool find_file(void)
{
	char directory[PATH_MAX - sizeof(FILE_NAME) - 1];
	if (!getcwd(directory, sizeof(directory)))
		die("cannot find out the current directory: %s", strerror(errno));
	for (char *slash = directory; slash && *directory; *slash = '\0') {
		snprintf(file.path, sizeof(file.path), "%s/" FILE_NAME, directory);
		if (!access(file.path, F_OK))
			return true;
		slash = strrchr(directory, '/');
	}
	if (!getcwd(directory, sizeof(directory)))
		die("cannot find out the current directory: %s", strerror(errno));
	snprintf(file.path, sizeof(file.path), "%s/" FILE_NAME, directory);
	return false;
}

// Ends with NULL, unlike those in the file.
static char **copy_items(const struct toml_value *value)
{
	char **items = calloc(value->count + 1, sizeof(*items));
	if (!items)
		die("out of memory");
	memcpy(items, value->items, value->count * sizeof(*items));
	return items;
}

static void read_setting(struct setup *setup, const struct toml_value *value)
{
	const struct setting *setting = find_setting(value->key, value->line);
	if (value->is_list != setting->is_list)
		die("%s, line %d: %s needs %s", file.path, value->line, value->key,
		    setting->is_list ? "a list, such as [\"a\", \"b\"]" : "a single text");
	setting->read(setup, copy_items(value));
}

static const struct setup *read_setup(int section)
{
	static struct setup setup;
	setup = (struct setup){.name = file.sections[section].name};
	for (int i = 0; i < file.value_count; i++) {
		if (file.values[i].section == section)
			read_setting(&setup, &file.values[i]);
	}
	if (!setup.image)
		die("the setup %s has no image. To choose one: fvm set %s image dev", setup.name,
		    setup.name);
	return &setup;
}

const struct setup *find_setup(const char *name)
{
	if (!find_file())
		return NULL;
	toml_read(&file);
	int section = toml_find_section(&file, name);
	return section < 0 ? NULL : read_setup(section);
}

// So that changes made at the same time do not undo each other. Ends with the process.
static void lock_directory(void)
{
	char directory[PATH_MAX];
	snprintf(directory, sizeof(directory), "%s", file.path);
	strrchr(directory, '/')[1] = '\0';
	int fd = open(directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (fd < 0 || flock(fd, LOCK_EX))
		die("cannot lock %s: %s", directory, strerror(errno));
}

static int open_setup(const char *name)
{
	bool is_there = find_file();
	if (is_there)
		lock_directory();
	toml_read(&file);
	int section = toml_find_section(&file, name);
	if (section < 0)
		die("there is no setup named %s%s%s (to make one: fvm new %s IMAGE)", name,
		    is_there ? " in " : "", is_there ? file.path : "", name);
	return section;
}

// ---- the commands

int new_setup(char **arguments)
{
	const char *name = arguments[0];
	if (!*name || name[strspn(name, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ"
					"0123456789_-")])
		die("'%s' cannot be the name of a setup: use letters, digits, _ and -", name);
	find_file();
	lock_directory();
	toml_read(&file);
	if (toml_find_section(&file, name) >= 0)
		die("there already is a setup named %s in %s (to see it: fvm show %s)", name,
		    file.path, name);
	read_image(&(struct setup){0}, arguments + 1);
	toml_add_section(&file, name, "image", arguments[1]);
	printf("%s is now in %s\nTo use it: fvm run %s -- COMMAND\nTo see and change its "
	       "settings: fvm show %s\n",
	       name, file.path, name, name);
	return 0;
}

static bool contains(char *const *items, int count, const char *text)
{
	for (int i = 0; i < count; i++) {
		if (!strcmp(items[i], text))
			return true;
	}
	return false;
}

int allow_servers(char **arguments)
{
	int section = open_setup(arguments[0]);
	const struct toml_value *old = toml_find(&file, section, "network");
	char *servers[TOML_MAX_ITEMS + 1] = {0};
	int count = 0;
	if (old) {
		read_setting(&(struct setup){0}, old);
		count = old->count;
		memcpy(servers, old->items, count * sizeof(*servers));
	}
	for (char **server = arguments + 1; *server; server++) {
		if (contains(servers, count, *server))
			continue;
		if (count == TOML_MAX_ITEMS)
			die("at most %d servers can be allowed", TOML_MAX_ITEMS);
		servers[count++] = *server;
	}
	read_network(&(struct setup){0}, servers);
	toml_set(&file, section, "network", servers, count, true);
	return 0;
}

int change_setup(char **arguments)
{
	int section = open_setup(arguments[0]);
	const struct setting *setting = find_setting(arguments[1], 0);
	char **items = arguments + 2;
	int count = 0;
	while (items[count])
		count++;
	if (count == 1 && !strcmp(items[0], NOTHING)) {
		if (setting->read == read_image)
			die("a setup needs an image");
		toml_remove(&file, section, setting->name);
		return 0;
	}
	if (count > 1 && !setting->is_list)
		die("%s can only have one value", setting->name);
	if (count > TOML_MAX_ITEMS)
		die("%s can have at most %d values", setting->name, TOML_MAX_ITEMS);
	setting->read(&(struct setup){0}, items);
	toml_set(&file, section, setting->name, items, count, setting->is_list);
	return 0;
}

static void show_setup(int section)
{
	const struct setup *setup = read_setup(section); // finds mistakes
	for (size_t i = 0; i < SETTING_COUNT; i++) {
		const struct setting *setting = &settings[i];
		const struct toml_value *value = toml_find(&file, section, setting->name);
		printf("%-10s", setting->name);
		for (int j = 0; value && j < value->count; j++)
			printf(" %s", value->items[j]);
		if (!value || !value->count)
			printf(" %s", setting->without);
		printf("\n%-10s   %s: fvm set %s %s %s\n", "", setting->meaning, setup->name,
		       setting->name, setting->example);
	}
	printf("\nTo allow more servers: fvm allow %s NAME...\nTo remove a setting: fvm set %s "
	       "SETTING none\n",
	       setup->name, setup->name);
}

int show_setups(char **arguments)
{
	if (arguments[0]) {
		show_setup(open_setup(arguments[0]));
		return 0;
	}
	if (find_file())
		toml_read(&file);
	if (!file.section_count)
		die("there is no setup here. To make one: fvm new NAME IMAGE");
	printf("In %s:\n", file.path);
	for (int i = 0; i < file.section_count; i++)
		printf("  %s\n", file.sections[i].name);
	printf("To see the settings of one: fvm show NAME\n");
	return 0;
}

void for_each_setup(void (*function)(const char *name))
{
	if (find_file())
		toml_read(&file);
	for (int i = 0; i < file.section_count; i++)
		function(file.sections[i].name);
}

void for_each_setting(void (*function)(const char *name, const char *meaning))
{
	for (size_t i = 0; i < SETTING_COUNT; i++)
		function(settings[i].name, settings[i].meaning);
}
