// SPDX-License-Identifier: GPL-2.0-only
// Tells the shells what can come next on the command line. See src/completion/.
#pragma once

#include <stddef.h>

// What an argument can be
enum {
	IMAGES = 1 << 0,
	SETUPS = 1 << 1,
	CHECKPOINTS = 1 << 2,
	RUNNING_VMS = 1 << 3,
	DEAD_VMS = 1 << 4,
	KEPT_VMS = 1 << 5, // that are not running
	SETTINGS = 1 << 6,
	LIMITS = 1 << 7,
	PATHS = 1 << 8, // here, or in a VM
	SOURCES = IMAGES | SETUPS | CHECKPOINTS,
};

struct completed_command {
	const char *name, *help;
	const unsigned *arguments; // of the first two. After that, we have nothing to offer
};

// `words` is what comes after "fvm", up to and including the word that is being typed, which may be
// empty. Ends with NULL, and there is a place before it that is ours. Prints one possible word in
// each line, with a tab and a description behind it. If it ends with / : or =, there is more to
// come. The lines ":files" and ":directories" stand for those on this computer, which the shell
// knows better how to complete.
void complete(const struct completed_command *commands, size_t count, char **words);
