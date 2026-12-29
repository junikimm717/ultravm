// SPDX-License-Identifier: GPL-2.0-only
// The terminal that fastvm was started from: keyboard input for the guest's serial port.
#pragma once
#include <stdbool.h>
#include <termios.h>

struct terminal {
	bool is_raw; // standard input is a terminal, and we have to restore its settings
	struct termios saved;
};
extern struct terminal terminal;

void terminal_make_raw(void);
void terminal_restore(void);
void *terminal_input_thread(void *unused);
