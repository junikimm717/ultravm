// SPDX-License-Identifier: GPL-2.0-only
// VMs that keep their disk when they are stopped.
#pragma once

#include <stdbool.h>

#include "guest_channel.h"
#include "vm.h"

// Makes a VM with a copy of the image's disk, without starting it.
void create_kept_vm(const char *image, const char *name);

bool is_kept_vm(const char *name);

// Sets up `options` for its disk, and returns the snapshot to start it from. The snapshot is made
// first if there is none that fits the disk.
const char *prepare_kept_vm(const char *name, struct vm_options *options);

// Lets the programs in the VM end, stops it, and prepares its next start. `disk` is from
// read_disk_path(). From `settings` this takes only the environment. Returns an exit status.
int stop_kept_vm(const char *name, const char *disk, const struct guest_command *settings);

// Deletes a VM that is not running, with its disk.
void remove_kept_vm(const char *name);

// Those that are not running.
void for_each_kept_vm(void (*function)(const char *name));

// Prints them.
void list_kept_vms(void);
