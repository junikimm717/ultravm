// SPDX-License-Identifier: GPL-2.0-only
// The user's terminal, while a command in a VM has it (-T).
#pragma once

#include <stdint.h>

struct terminal_size {
	uint16_t rows, columns; // in this order in FRAME_TERMINAL
};

// From now on every key goes to the command, also Ctrl-C. Undone when fvm exits.
// Returns a file descriptor that becomes readable when the size of the terminal changes.
int take_over_terminal(void);

struct terminal_size terminal_size(void);

// Call this when the file descriptor is readable.
void acknowledge_size_change(int size_changes);
