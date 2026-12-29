// SPDX-License-Identifier: GPL-2.0-only
// Making an image from a running VM.
#pragma once

#include "guest_channel.h"

// Copies the disk of the VM, which goes on running, and starts it once to take a snapshot. From
// `settings` this takes only the environment and the deadline. Returns an exit status.
int save_vm(const char *vm_name, const char *image_name, const struct guest_command *settings);
