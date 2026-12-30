// SPDX-License-Identifier: GPL-2.0-only
// Reads and changes files in the format TOML, as far as fvm.toml needs it: sections with strings,
// and lists of strings. Everything else is refused with a message, and ends the program.
#pragma once

#include <limits.h>
#include <stdbool.h>
#include <stddef.h>

#define TOML_MAX_SECTIONS 64
#define TOML_MAX_VALUES 512
#define TOML_MAX_ITEMS 256 // of a list

struct toml_value {
	int section; // its place in the list of sections
	int line;
	char *key;
	char **items; // just one if it is a string
	int count;
	bool is_list;
	size_t start, end; // where the value is in the text
};

struct toml_section {
	char *name;
	size_t end; // where another value can be added
};

struct toml_file {
	char path[PATH_MAX];
	char *text;
	size_t length;
	struct toml_section sections[TOML_MAX_SECTIONS];
	int section_count;
	struct toml_value values[TOML_MAX_VALUES];
	int value_count;
};

// The path has to be in the struct already. A file that does not exist is empty.
void toml_read(struct toml_file *file);

// Each of these writes the file with one change, and leaves everything else as it is, also the
// comments. What is in the struct is out of date afterwards.
void toml_add_section(const struct toml_file *file, const char *name, const char *key,
		      const char *value);
void toml_set(const struct toml_file *file, int section, const char *key, char *const *items,
	      int count, bool is_list);
void toml_remove(const struct toml_file *file, int section, const char *key);

const struct toml_value *toml_find(const struct toml_file *file, int section, const char *key);
int toml_find_section(const struct toml_file *file, const char *name); // -1: there is none
