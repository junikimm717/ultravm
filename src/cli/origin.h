// SPDX-License-Identifier: GPL-2.0-only
// What a VM is started from: files for fastvm, and its ancestors for people.
//
// Only fvm writes this down, and the VM has no part in it. For what a VM has saved itself says
// nothing about files, because the VM may be hostile. See src/vmm/layers.h.
#pragma once

#include <stdbool.h>
#include <stddef.h>

struct text_list {
	char **items;
	int count;
};

struct origin {
	bool is_of_this_build;  // or else fastvm cannot use the files
	char *image;            // the snapshot of the image that it began with, or NULL
	char *disk;             // that of the image, or NULL: fastvm finds it in the snapshot
	struct text_list files; // the last one is the snapshot, and is based on those before
	// Of a running VM: what it may have been saved to. It uses some of them itself
	struct text_list saved;
	// For fvm tree. Each has a kind, a name and something unique, such as "vm job1 5f3a92c1"
	struct text_list ancestors;
	int lock; // keeps the files from being deleted while it is open; or -1
};

void add_text(struct text_list *list, const char *format, ...)
    __attribute__((format(printf, 2, 3)));

// Whether one of the items is this.
bool has_text(const struct text_list *list, const char *text);

// For an image, which has nothing below it. Either of the last two may be NULL.
struct origin origin_of_snapshot(const char *snapshot, const char *disk, const char *image_name);

const char *snapshot_of(const struct origin *origin);

// Returns false if there is no such file.
bool read_origin(const char *path, struct origin *origin);

// Replaces the file at once.
void write_origin(const char *path, const struct origin *origin);

// Eight hexadecimal digits, or as many as fit.
void make_random_id(char *id, size_t size);
