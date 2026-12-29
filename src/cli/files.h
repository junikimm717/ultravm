// SPDX-License-Identifier: GPL-2.0-only
// Copying directories into and out of a VM.
#pragma once

#include "guest_channel.h"

// Both copy the contents of a directory and return an exit status like run_in_guest(). From
// `settings` they take only the environment, the deadline and when_started.
int push_directory(int channel, const struct guest_command *settings, const char *host_directory,
		   const char *guest_directory);

// host_directory must not exist yet.
int pull_directory(int channel, const struct guest_command *settings, const char *guest_directory,
		   const char *host_directory);
