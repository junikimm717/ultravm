// SPDX-License-Identifier: GPL-2.0-only
// Setups: options for fvm run and start that have a name, in the file fvm.toml of a project.
#pragma once

#include <stdbool.h>

// NULL and 0 stand for what is not set.
struct setup {
	const char *name, *image;
	const char *copy;      // a directory, as a path that is always valid
	const char *directory; // in the VM
	const char *disk;      // in MiB
	const char *time_text; // as in the file
	double time;           // in seconds
	bool all_servers;
	char **servers, **variables; // both end with NULL
};

// Looks in the current directory and all above it. Returns NULL if there is none of this name.
const struct setup *find_setup(const char *name);

// These are commands. Each takes what follows its name, and returns the exit status.
int new_setup(char **arguments);
int allow_servers(char **arguments);
int change_setup(char **arguments);
int show_setups(char **arguments);

// All setups that can be used in this directory, and all settings that one can have.
void for_each_setup(void (*function)(const char *name));
void for_each_setting(void (*function)(const char *name, const char *meaning));
