// SPDX-License-Identifier: GPL-2.0-only
// The files that running VMs are saved to by fvm fork and fvm checkpoint, and the names of
// checkpoints. layers.c says how they are kept.
#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "origin.h"

struct new_layer {
	char path[4096];
	int writing, reading; // the same file, opened twice. The second has a lock on it
};

// A new file in the home of this VM. Until finish_layer(), it counts as based on all that the VM
// has ever used. Changes the origin: a file of the image may be replaced by another name for it.
struct new_layer create_layer(struct origin *origin);

// Stores what the layer is based on. After this it can be used.
void finish_layer(const char *path, const struct origin *origin);

void delete_layer(const char *path);

// Gives a checkpoint its name, and makes sure that it survives a power failure.
void name_checkpoint(const char *name, const char *layer_path);

// Exits with a message if there cannot be a checkpoint with this name.
void check_checkpoint_name(const char *name);

bool is_checkpoint(const char *name);

// Returns false if there is none of this name. Exits if it cannot be started any more.
bool find_checkpoint(const char *name, struct origin *origin);

void remove_checkpoint(const char *name);

// Calls the function for each one in this home, with the path of its layer.
void for_each_checkpoint(const char *home,
			 void (*function)(const char *name, const char *layer_path));

// Where an image or layer is: a directory like that of fvm_home().
void home_of_file(char *home, size_t size, const char *file);

// The path of the description that belongs to a layer.
void origin_path_of_layer(char *path, size_t size, const char *layer_path);

// Deletes the layers that no running VM and no checkpoint needs, from the home of this file.
void delete_unused_layers(const char *file);
