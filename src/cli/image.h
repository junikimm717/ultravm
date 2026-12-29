// SPDX-License-Identifier: GPL-2.0-only
// Named images, and the snapshots that belong to them.
#pragma once

#include <stddef.h>
#include <stdnoreturn.h>

// Returns the snapshot file for an image name, after making it if necessary. The path of a snapshot
// file is returned as it is.
const char *find_snapshot(const char *name_or_file);

// Prints what a snapshot of this disk, made now, would be good for. For fvm-image, which stores it.
void print_snapshot_key(const char *disk);

// Becomes fvm-image. arguments[0] is replaced.
noreturn void run_image_tool(char **arguments);

// Writes the path of a program that is installed next to fvm.
void path_next_to_fvm(char *path, size_t size, const char *program);
