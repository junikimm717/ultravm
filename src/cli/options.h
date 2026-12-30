// SPDX-License-Identifier: GPL-2.0-only
// The options of fvm's commands, from the command line and from setups.
#pragma once

#include <stdbool.h>
#include <stdnoreturn.h>

#include "guest_channel.h"
#include "setup.h"
#include "vm.h"

struct options {
	struct vm_options vm;
	struct guest_command command;
	const char *upload; // a directory to copy into the VM first
	char *download;     // what to copy out of the VM at the end, as VM_DIR=HOST_DIR
	double time_limit;  // in seconds, 0 for none
	bool keep;          // the disk, when the VM is stopped
	bool has_write_budget;
};

// The help is that of the command. This prints its first line.
noreturn void explain_usage(const char *command, const char *help);

// Returns the arguments after the options.
char **parse_options(struct options *options, const char *command, const char *help, int argc,
		     char **argv);

void use_terminal(struct options *options);

// What the setup says about the VM itself. Options that were given win.
void use_setup(struct options *options, const struct setup *setup);

// The same for what it says about the command.
void use_setup_for_command(struct options *options, const struct setup *setup);
