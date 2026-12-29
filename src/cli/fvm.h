// SPDX-License-Identifier: GPL-2.0-only
// What all parts of fvm need: its identity, its exit statuses, and how it reports errors.
#pragma once

#include <stdio.h>
#include <stdlib.h>

// Identifies the source code of this build. A snapshot only works with the build that made it.
#ifndef FVM_ID
#define FVM_ID "unversioned"
#endif

// Any other exit status of fvm is that of the command in the VM.
#define EXIT_NO_PLACE 123
#define EXIT_TIME_LIMIT 124
#define EXIT_FVM_FAILED 125

#define die(...)                                                                                   \
	do {                                                                                       \
		fprintf(stderr, "fvm: " __VA_ARGS__);                                              \
		fputc('\n', stderr);                                                               \
		exit(EXIT_FVM_FAILED);                                                             \
	} while (0)
