// SPDX-License-Identifier: GPL-2.0-only
// fvm cp: copies files and directories between this computer and a running VM.
#pragma once

#include "guest_channel.h"

// One of the two is NAME:PATH, in a VM. Where things end up follows the rules of cp -r and scp.
// Returns an exit status like run_in_guest(). Takes the same from `settings` as push_directory().
int copy(const char *source, const char *target, const struct guest_command *settings);
