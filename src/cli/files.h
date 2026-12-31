// SPDX-License-Identifier: GPL-2.0-only
// Copying files and directories into and out of a VM.
#pragma once

#include <stdbool.h>

#include "guest_channel.h"

// All return an exit status like run_in_guest(). From `settings` they take only the environment,
// the deadline and when_started.

// Copies what is in host_directory into guest_directory, or if that exists, into `name` in there,
// unless that is empty.
int push_directory(int channel, const struct guest_command *settings, const char *host_directory,
		   const char *guest_directory, const char *name);

// host_directory must not exist yet.
int pull_directory(int channel, const struct guest_command *settings, const char *guest_directory,
		   const char *host_directory);

// To guest_path, or if that is a directory, to `name` in there.
int push_file(int channel, const struct guest_command *settings, const char *host_file,
	      const char *guest_path, const char *name);

// Replaces host_file if it exists.
int pull_file(int channel, const struct guest_command *settings, const char *guest_file,
	      const char *host_file, bool is_program);
