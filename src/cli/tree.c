// SPDX-License-Identifier: GPL-2.0-only
// fvm tree: which VMs and checkpoints come from which.
//
// Each of them knows all its ancestors, see origin.h. So there is no list to keep up to date: those
// that exist are put together to a tree, and it also shows ancestors that are gone.
#define _GNU_SOURCE
#include "tree.h"

#include <limits.h>
#include <stdbool.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include "fvm.h"
#include "home.h"
#include "layers.h"
#include "origin.h"
#include "vm.h"
#include "vm_files.h"

struct node {
	const char *text; // as in struct origin
	char state[64];   // empty: it is gone
	struct node *children, *next;
};

static struct node root;

// In the order in which they were added
static struct node *child_of(struct node *parent, const char *text)
{
	struct node **place = &parent->children;
	while (*place && strcmp((*place)->text, text))
		place = &(*place)->next;
	if (!*place) {
		*place = calloc(1, sizeof(**place));
		if (!*place)
			die("not enough memory");
		(*place)->text = text;
	}
	return *place;
}

static struct node *add_ancestors(const struct origin *origin)
{
	struct node *node = &root;
	for (int i = 0; i < origin->ancestors.count; i++)
		node = child_of(node, origin->ancestors.items[i]);
	return node;
}

static void add_vm(const char *name, bool is_running)
{
	char path[PATH_MAX], disk[PATH_MAX];
	struct origin origin;
	vm_file_path(path, sizeof(path), name, "origin");
	if (!is_running || !read_origin(path, &origin))
		return;
	bool is_kept = read_disk_path(disk, sizeof(disk), name);
	snprintf(add_ancestors(&origin)->state, sizeof(root.state), "running%s",
		 is_kept ? ", kept" : "");
}

static void describe_age(char *text, size_t size, time_t then)
{
	static const struct {
		long seconds;
		const char *name;
	} units[] = {{86400, "day"}, {3600, "hour"}, {60, "minute"}, {1, "second"}};
	long age = time(NULL) - then;
	size_t i = 0;
	while (age < units[i].seconds && units[i].seconds > 1)
		i++;
	long count = age < 0 ? 0 : age / units[i].seconds;
	snprintf(text, size, "%ld %s%s ago", count, units[i].name, count == 1 ? "" : "s");
}

static void add_checkpoint(const char *name, const char *layer_path)
{
	char path[PATH_MAX], age[32], text[PATH_MAX + 64];
	struct origin origin;
	struct stat info;
	origin_path_of_layer(path, sizeof(path), layer_path);
	if (!read_origin(path, &origin) || stat(layer_path, &info))
		return;
	snprintf(text, sizeof(text), "checkpoint %s %s", name, strrchr(layer_path, '/') + 1);
	struct node *node = child_of(add_ancestors(&origin), strdup(text));
	describe_age(age, sizeof(age), info.st_mtime);
	snprintf(node->state, sizeof(node->state), "checkpoint, %s, %lld MB%s", age,
		 (long long)info.st_blocks * 512 / 1000000,
		 origin.is_of_this_build ? "" : ", of another version of fvm");
}

static void print_node(const struct node *node, const char *indentation, const char *branch)
{
	char kind[16] = "", name[128] = "";
	sscanf(node->text, "%15s %127s", kind, name);
	const char *state = *node->state ? node->state : strcmp(kind, "image") ? "gone" : "image";
	printf("%s%s%s  (%s)\n", indentation, branch, name, state);
}

static void print_children(const struct node *parent, const char *indentation)
{
	size_t size = strlen(indentation) + sizeof("│  ");
	char *deeper = malloc(size);
	if (!deeper)
		die("not enough memory");
	for (const struct node *node = parent->children; node; node = node->next) {
		bool is_top = parent == &root;
		print_node(node, indentation, is_top ? "" : node->next ? "├─ " : "└─ ");
		snprintf(deeper, size, "%s%s", indentation,
			 is_top       ? ""
			 : node->next ? "│  "
				      : "   ");
		print_children(node, deeper);
	}
	free(deeper);
}

void show_tree(void)
{
	for_each_checkpoint(fvm_home(), add_checkpoint);
	for_each_vm(add_vm);
	print_children(&root, "");
}
