// SPDX-License-Identifier: GPL-2.0-only
// Where fvm keeps its images, and its settings.
#pragma once

#include <stddef.h>

// The directory with the images: $FVM_HOME, or the .fvm of the project that we are in, or the one
// of the user.
const char *fvm_home(void);

// Makes a .fvm in the current directory. From then on it is used there and below.
void init_project(void);

// Writes the path of a file with settings. It depends on nothing but the user, so that everybody
// whose VMs have to be counted together finds the same one.
void settings_file(char *path, size_t size, const char *name);

// Creates the directories that a file is in.
void make_directories_for(const char *file);
