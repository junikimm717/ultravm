// SPDX-License-Identifier: GPL-2.0-only
// Named images, and the snapshots that belong to them.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdnoreturn.h>

// In the directory from fvm_home()
#define IMAGE_DIRECTORY "images"
#define VM_DIRECTORY "vms"

// Returns the snapshot file for the name or ID of an image, after making it if necessary. The path
// of a snapshot file is returned as it is.
const char *find_snapshot(const char *name_or_file);

// Whether the name means an image to find_snapshot(), or could do so.
bool is_image(const char *name);

// Their names. One can have several.
void for_each_image(void (*function)(const char *name));

// The same for the disk of an image or of a VM that keeps its own: the disk has the same name as
// the snapshot, but for its end. Returns NULL if this is any other file.
const char *disk_of_snapshot(const char *snapshot);

// After find_snapshot(): a file descriptor. The image is not deleted until every copy of it is
// closed, so the VM has to have one. -1 if it was the path of a file.
int image_lock_fd(void);

// The same for a VM that keeps its disk, see kept.h.
const char *find_kept_snapshot(const char *vm_name);

// To be called before anything writes to a disk: its snapshot is no longer valid from here on, not
// even after a power failure.
void invalidate_snapshot(const char *disk);

// Prints what a snapshot of this disk, made now, would be good for. For fvm-image, which stores it.
void print_snapshot_key(const char *disk);

// Becomes fvm-image. arguments[0] is replaced.
noreturn void run_image_tool(char **arguments);

// Runs fvm-image, with our stderr for all it has to say. Returns whether it succeeded.
bool call_image_tool(char **arguments);

// Writes the path of a program that is installed next to fvm.
void path_next_to_fvm(char *path, size_t size, const char *program);
