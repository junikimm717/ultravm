// SPDX-License-Identifier: GPL-2.0-only
// Reading from connections, and passing on what comes over them.
#pragma once

#include <stdbool.h>
#include <stddef.h>

// Returns false if the connection ends before that, or at the time limit.
bool read_exactly(int fd, void *data, size_t length);

// With a time limit for reading, or without one if it is 0. A hostile VM may never answer.
void limit_reading(int fd, int seconds);

// Connects the two in both directions, until nothing can come any more. Closes neither.
void relay(int one, int other);
