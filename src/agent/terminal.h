// SPDX-License-Identifier: GPL-2.0-only
// Terminals for commands that a person uses, such as shells and editors.
#pragma once

// A pseudo-terminal: what is written to one side can be read from the other.
struct terminal {
	int ours, theirs; // the second is for the command. -1 if it could not be made
};

struct terminal open_terminal(void);

// The payload of FRAME_TERMINAL. Also tells the programs in the terminal that the size has changed.
void set_terminal_size(int terminal, const unsigned char *payload, unsigned int length);

// Makes it the terminal of this process, so that for example Ctrl-C reaches it.
void adopt_terminal(int terminal);
