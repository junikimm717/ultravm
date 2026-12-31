// SPDX-License-Identifier: GPL-2.0-only
// fvm start: VMs that stay.
#pragma once

#include <stdbool.h>

#include "options.h"

// From the name of an image or checkpoint. Makes what is missing, or exits with a message.
struct origin find_origin(const char *name);

// Makes one, and waits until it is ready. `image` is NULL for a VM that was kept before.
int start_vm_to_stay(const char *image, const char *name, struct options *options);

// Waits until programs can run in it. If they cannot, stops the VM, and says why. From `settings`
// this takes only the environment.
bool is_ready(const struct vm *vm, const char *name, const struct guest_command *settings);

// Prints the VM's messages. If it has failed, waits a little for the last ones.
void show_last_messages(const struct vm *vm, bool has_failed);
